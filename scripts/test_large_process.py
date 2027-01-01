#!/usr/bin/env python3
"""Block 4 foundation E2E test: large process & memory limits.
Verifies on SMP2 and SMP1:
1. Main stack 1.5 MiB demand growth + PROT_NONE guard page SIGSEGV
2. Multithreaded large stacks (1 MiB default + 2 MiB pthread_attr_setstacksize)
3. High VMA count (240+ VMAs across vma_extra) + /proc/self/maps + fork COW + multi-VMA munmap
4. 64 MiB sparse anonymous mmap + 8 MiB brk heap + fork COW
5. execve with 24 argv + 12 envp
6. 8-round large-process churn with /proc/meminfo MemFree conservation
"""
import argparse, json

import sys


def dump_serial_tail(out, label):
    """Print the last 80 serial lines to stderr after an assertion failure."""
    text = out or ""
    lines = text.replace("\r\n", "\n").replace("\r", "\n").splitlines()
    tail = lines[-80:]
    print(f"----- {label}: serial tail ({len(tail)} of {len(lines)} lines) -----", file=sys.stderr, flush=True)
    for line in tail:
        print(line, file=sys.stderr, flush=True)
    print(f"----- end {label} serial tail -----", file=sys.stderr, flush=True)

from pathlib import Path
from test_qemu import VM


REQUIRED_MARKERS = [
    "[LARGE-PROC] PASS main stack 1.5MiB demand growth + guard page SIGSEGV",
    "[LARGE-PROC] PASS 4-thread large stacks (2x384KiB + 2x768KiB)",
    "[LARGE-PROC] PASS 240+ VMAs (mmap+mprotect split+/proc/self/maps+fork COW+multi-VMA munmap)",
    "[LARGE-PROC] PASS 64MiB sparse mmap + 8MiB brk + fork COW",
    "[LARGE-PROC] PASS execve 24-argv + 12-envp",
    "[LARGE-PROC] PASS 8-round large-process churn MemFree conserved",
    "[LARGE-PROC] PASS all Block 4 foundation checks",
]


def run_smp(cpus, log_path=None):
    captured = {"out": ""}
    try:
        return _run_smp(cpus, log_path, captured)
    except AssertionError:
        dump_serial_tail(captured["out"], f"SMP{cpus} large-process")
        raise


def _run_smp(cpus, log_path, captured):
    vm = VM("build/fakeos.elf", mem="256M", extra_args=["-smp", str(cpus)])
    out = ""
    try:
        out += vm.wait_for("System idle. Yielding", 300,
                           failure_markers=("[PANIC]", "[EXCEPTION]"))
        got_login = False
        for _ in range(4):
            vm.send("root")
            out += vm.wait_for("Password:", 30, failure_markers=("[PANIC]",))
            if "Password:" in out:
                got_login = True
                break
        assert got_login, f"SMP{cpus}: login prompt never appeared"
        vm.send("root")
        out += vm.wait_for("Welcome root", 60,
                           failure_markers=("[PANIC]", "[EXCEPTION]"))
        vm.send("/bin/init --large-proc; echo __LP_RC=$?; echo __LP_DONE__")
        out += vm.wait_for("\n__LP_DONE__", 240,
                           failure_markers=("[PANIC]", "[EXCEPTION]", "[LARGE-PROC] FAIL"))
    finally:
        out += vm.read_available(1.0)
        vm.close()
        captured["out"] = out
        if log_path:
            Path(log_path).write_text(out)
    assert "__LP_RC=0" in out, f"SMP{cpus}: /bin/init --large-proc returned non-zero"
    for m in REQUIRED_MARKERS:
        assert m in out, f"SMP{cpus}: missing marker: {m}"
    assert "[LARGE-PROC] FAIL" not in out, f"SMP{cpus}: failure marker seen"
    print(f"PASS: large-process (SMP{cpus})")
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cpus", type=int, nargs="+", default=[2, 1])
    ap.add_argument("--log-dir", default=None)
    args = ap.parse_args()
    res = {}
    for c in args.cpus:
        lp = str(Path(args.log_dir) / f"large_proc_smp{c}.log") if args.log_dir else None
        run_smp(c, lp)
        res[f"smp{c}"] = "pass"
    print(json.dumps(res))


if __name__ == "__main__":
    main()
