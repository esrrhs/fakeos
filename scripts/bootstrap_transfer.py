"""Bounded, integrity-checked transport for the complete bootstrap artifact."""
import base64
import hashlib
import os
from pathlib import Path
import re
import subprocess
import struct
import time

MAX_IMAGE_BYTES = 64 * 1024 * 1024
# QEMU's emulated UART can fall well below the nominal line rate while the
# guest is producing a large base64 stream. Keep the deadline finite, but use
# a conservative measured floor so a complete image is not rejected merely
# because the final frame is still in the serial pipe.
MIN_BINARY_BYTES_PER_SECOND = 16 * 1024
MAX_TRANSFER_SECONDS = 2400
STALL_SECONDS = 60
CHUNK = 12288
END = b"===DUMP/END==="
DONE = re.compile(rb"(?:^|[\r\n]|===DUMP/END===)dumpbin: sent ([0-9]+) bytes\r?\n")
FRAME = re.compile(
    rb"===DUMP/BEGIN name=fakeos-new len=([0-9]+)===\s*(.*?)===DUMP/END===",
    re.S,
)


def dump_transfer_budget(expected_size):
    """Host-validated bytes only: 60s startup + 16KiB/s, floor120, cap2400.

    This is a conservative measured floor for QEMU's emulated UART under
    TCG while the guest emits base64. It allows slow hosts to finish without
    creating an unbounded guest-controlled deadline.
    """
    if type(expected_size) is not int or not 0 < expected_size <= MAX_IMAGE_BYTES:
        raise ValueError("expected bootstrap size outside trusted 1..64MiB bound")
    seconds = 60 + (expected_size + MIN_BINARY_BYTES_PER_SECOND - 1) // MIN_BINARY_BYTES_PER_SECOND
    return min(MAX_TRANSFER_SECONDS, max(120, seconds))


# Assembler and blob objects in Makefile OBJS that kbuild does not recompile.
_NON_C_OBJS = {
    "boot", "io", "desc", "switch", "sysentry", "setjmp",
    "ap_tramp_blob", "m5blob", "userblob",
}

# Modules that must stay in the guest rebuild even as the total count grows.
_REQUIRED_C_MODULES = {
    ("flrt", "flrt"),
    ("kernel", "native"),
    ("kernel", "natcap"),
    ("kernel", "epoll"),
    ("kernel", "tsc"),
    ("kernel", "kmain"),
}


def load_bootstrap_modules():
    """Parse user/kbuild.c and the Makefile OBJS C-module list; they must match.

    The previous hardcoded count of 43 went stale when flrt was added to both
    lists in dbaa91b, so the host reference oracle now derives the expected set
    from those manifests instead of a magic number.
    """
    source = Path("user/kbuild.c").read_text()
    block = re.search(r"static const struct mod_entry modules\[\]\s*=\s*\{(.*?)\n\};", source, re.S)
    if block is None:
        raise ValueError("cannot find bootstrap module manifest")
    modules = re.findall(r'\{\s*"(\w+)"\s*,\s*"(\w+)"\s*\}', block[1])
    makefile = Path("Makefile").read_text()
    objs = re.search(r"^OBJS := \\\n((?:.*\\\n)*.*\n)", makefile, re.M)
    if objs is None:
        raise ValueError("cannot find Makefile OBJS list")
    c_names = [n for n in re.findall(r"\$\(BUILD_DIR\)/([A-Za-z0-9_]+)\.o", objs[1])
               if n not in _NON_C_OBJS]
    names = [name for _, name in modules]
    if (not modules
            or modules[-1] != ("kernel", "kmain")
            or len(set(modules)) != len(modules)
            or names != c_names
            or not _REQUIRED_C_MODULES.issubset(set(modules))):
        raise ValueError(
            "reference must include every Makefile C module, including "
            "flrt, native, natcap, epoll, tsc and kmain"
        )
    return modules


def load_lua_kernel_modules():
    """Parse user/kbuild.c's lua_modules[] manifest and validate on-disk .lua sources."""
    source = Path("user/kbuild.c").read_text()
    block = re.search(r"static const struct mod_entry lua_modules\[\]\s*=\s*\{(.*?)\n\};", source, re.S)
    if block is None:
        return []
    lua_mods = re.findall(r'\{\s*"(\w+)"\s*,\s*"(\w+)"\s*\}', block[1])
    all_mods = set(load_bootstrap_modules())
    for pkg, name in lua_mods:
        if (pkg, name) not in all_mods:
            raise ValueError(f"lua_modules entry {pkg}/{name} missing from modules[]")
        if not Path(pkg, f"{name}.lua").is_file():
            raise ValueError(f"missing Fakelua kernel source {pkg}/{name}.lua")
        if Path(pkg, f"{name}.c").exists():
            raise ValueError(f"stale legacy C source {pkg}/{name}.c still present")
    return lua_mods


def expected_kernel_module_count():
    """Number of C modules the in-OS rebuild must account for, byte-identical."""
    return len(load_bootstrap_modules())


def prepare_reference_image():
    """Use the actual built linker on trusted staged refs/asm (Linux CI).

    This native run is ONLY an oracle for byte count/hash. It never substitutes
    for guest compilation, linking, serial transfer, or second-boot acceptance.
    """
    modules = load_bootstrap_modules()
    paths = ["asm/boot.o"] + [f"ref/{p}/{n}.o" for p, n in modules]
    # Keep this list aligned with user/kbuild.c's ldfake @response file, including
    # setjmp.o: flrt resolves fl_setjmp/fl_longjmp from arch/x86_64/setjmp.S.
    paths += [f"asm/{n}.o" for n in (
        "desc", "io", "sysentry", "switch", "setjmp", "ap_tramp_blob", "userblob", "m5stub")]
    args = Path("build/fakeos-reference.args").resolve()
    output = Path("build/fakeos-reference.elf").resolve()
    args.write_text("\n".join(paths) + "\n")
    subprocess.run([str(Path("build/user/ldfake.elf").resolve()), "-o", str(output),
                    "@" + str(args)], cwd="build/m5stage", check=True, timeout=60)
    size = output.stat().st_size
    dump_transfer_budget(size)  # Validate the trusted oracle before reading it.
    data = output.read_bytes()
    if data[:5] != b"\x7fELF\x01" or data[0x1000:0x1004] != bytes.fromhex("02b0ad1b"):
        raise ValueError("native reference is not a multiboot ELF32 image")
    phoff = struct.unpack_from("<I", data, 28)[0]
    phnum = struct.unpack_from("<H", data, 44)[0]
    if phnum != 2 or phoff + phnum * 32 > size:
        raise ValueError("invalid native reference program headers")
    headers = [struct.unpack_from("<IIIIIIII", data, phoff + i * 32) for i in range(phnum)]
    if any(p[0] != 1 or p[5] < p[4] for p in headers) or max(p[1] + p[4] for p in headers) != size:
        raise ValueError("reference size does not match loadable file ranges")
    return size, hashlib.sha256(data).hexdigest()


def capture_dump(stream, selector, expected_size):
    """Finite total + complete-frame stall + byte bounds; never claims validity.

    Integrity is independently checked by decode_dumpbin. Incoming noise does
    not renew the stall timer: only a completed frame advances it.
    """
    budget = dump_transfer_budget(expected_size)
    deadline = time.monotonic() + budget
    progress = time.monotonic()
    # Base64 plus per-frame headers, bounded extra console noise.
    wire_limit = ((expected_size + 2) // 3) * 4 + ((expected_size + CHUNK - 1) // CHUNK) * 128 + 1048576
    chunks, suffix, count = [], b"", 0
    reason = "eof"
    while True:
        now = time.monotonic()
        if now >= deadline:
            reason = "deadline"
            break
        if now - progress >= STALL_SECONDS:
            reason = "stalled"
            break
        ready = selector.select(min(0.2, deadline - now, STALL_SECONDS - (now - progress)))
        if not ready:
            continue
        data = os.read(stream.fileno(), 32768)
        if not data:
            break
        count += len(data)
        if count > wire_limit:
            reason = "output limit"
            break
        chunks.append(data)
        scan = suffix + data
        end = scan.rfind(END)
        if end >= 0 and end + len(END) > len(suffix):
            progress = time.monotonic()
        if DONE.search(scan):
            reason = "completion line"
            break
        suffix = scan[-128:]
    return b"".join(chunks).decode("utf-8", "surrogateescape"), reason


def decode_dumpbin(captured, expected_size, expected_digest):
    """Reject missing/truncated/corrupt/reordered output, even complete prefixes."""
    dump_transfer_budget(expected_size)
    raw = captured if isinstance(captured, bytes) else captured.encode("utf-8", "surrogateescape")
    matches = list(FRAME.finditer(raw))
    done = DONE.findall(raw)
    if len(done) != 1 or int(done[0]) != expected_size:
        raise ValueError("missing completion line or wrong total size")
    if (not matches or raw.count(b"===DUMP/BEGIN") != len(matches)
            or raw.count(END) != len(matches)):
        raise ValueError("missing/incomplete dump frame")
    chunks, declared = [], 0
    for match in matches:
        n = int(match[1])
        if not 0 < n <= CHUNK or declared + n > expected_size:
            raise ValueError("dump frame outside expected size")
        data = base64.b64decode(b"".join(match[2].split()), validate=True)
        if len(data) != n:
            raise ValueError("dump frame length mismatch")
        declared += n
        chunks.append(data)
    blob = b"".join(chunks)
    if declared != expected_size or hashlib.sha256(blob).hexdigest() != expected_digest:
        raise ValueError("incomplete or corrupt bootstrap image (size/SHA256)")
    return blob, len(matches), declared
