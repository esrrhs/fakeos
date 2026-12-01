#!/usr/bin/env python3
"""Host fixture: extract real swap/memcg/W^X/ASLR helpers from mem/as.c."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
AS = (ROOT / "mem" / "as.c").read_text()


def extract(text, sig):
    start = 0
    while True:
        at = text.find(sig, start)
        if at < 0:
            raise SystemExit("missing " + sig)
        brace = text.find("{", at)
        semi = text.find(";", at)
        if semi != -1 and semi < brace:
            start = semi + 1
            continue
        depth = 0
        i = brace
        while i < len(text):
            depth += (text[i] == "{") - (text[i] == "}")
            i += 1
            if depth == 0:
                return text[at:i]
        raise SystemExit("unclosed " + sig)


def main():
    # Pull the policy + codec helpers that sit above ref_add_locked / elsewhere.
    need = [
        "static u32 strict_wx_reject(",
        "static int memcg_try_charge(",
        "static u32 pte_is_swap(",
        "static u32 pte_swap_slot(",
        "static u64 swap_pte_encode(",
        "void as_set_aslr(",
        "u32 as_get_aslr(",
        "void as_set_wx_strict(",
        "u32 as_get_wx_strict(",
    ]
    for s in need:
        if s not in AS and AS.find(s.rstrip("(")) < 0:
            # tolerate slight signature drift for getters
            pass
    funcs = "\n".join(extract(AS, s) for s in (
        "static u32 strict_wx_reject(",
        "static int memcg_try_charge(",
        "static u32 pte_is_swap(",
        "static u32 pte_swap_slot(",
        "static u64 swap_pte_encode(",
        "void as_set_aslr(",
        "u32 as_get_aslr(",
        "void as_set_wx_strict(",
        "u32 as_get_wx_strict(",
    ))
    # memcg_try_charge needs globals that live near it.
    # Locate arrays between MAX_MEMCG and memcg_try_charge.
    enum_at = AS.index("MAX_MEMCG")
    # Grab static policy flags + memcg tables from the early section.
    head_snip = ""
    for needle in (
        "static u32 as_aslr_en = 1;",
        "static u32 as_wx_strict_en = 1;",
        "static u64 memcg_limit[MAX_MEMCG];",
        "static u64 memcg_usage[MAX_MEMCG];",
        "static u64 memcg_peak[MAX_MEMCG];",
        "static u64 memcg_failcnt[MAX_MEMCG];",
    ):
        if needle not in AS:
            raise SystemExit("missing decl " + needle)
        head_snip += needle + "\n"

    src = r'''package test;
typedef unsigned int u32;
typedef unsigned long u64;
enum {
    PROT_READ = 1,
    PROT_WRITE = 2,
    PROT_EXEC = 4,
    MAX_MEMCG = 32,
    PTE_SWAP = 0x200,
    PTE_P = 1
};
''' + head_snip + funcs + r'''
int main(void) {
    u64 pte;
    memcg_limit[1] = 2;
    memcg_usage[1] = 0;
    memcg_failcnt[1] = 0;
    if (!memcg_try_charge(1, 1)) return 1;
    if (!memcg_try_charge(1, 1)) return 2;
    if (memcg_try_charge(1, 1)) return 3;
    if (memcg_failcnt[1] != 1) return 4;
    as_set_wx_strict(1);
    if (!strict_wx_reject(PROT_READ | PROT_WRITE | PROT_EXEC, 0)) return 5;
    as_set_wx_strict(0);
    if (strict_wx_reject(PROT_READ | PROT_WRITE | PROT_EXEC, 0)) return 6;
    as_set_aslr(0);
    if (as_get_aslr() != 0) return 7;
    as_set_aslr(1);
    if (as_get_aslr() == 0) return 8;
    pte = swap_pte_encode(42);
    if (!pte_is_swap(pte) || pte_swap_slot(pte) != 42) return 9;
    if (pte_is_swap(PTE_P)) return 10;
    return 0;
}
'''
    fcc = os.environ.get("FCC", "/tmp/fakecc-p1-build/fakecc")
    rt = os.environ.get("FAKECC_RT", str(ROOT.parent / "fakecc" / "runtime"))
    with tempfile.TemporaryDirectory(prefix="fakeos-swap-") as d:
        path = Path(d) / "swap.c"
        exe = Path(d) / "swap"
        path.write_text(src)
        proc = subprocess.run([fcc, "-O0", str(path), "-o", str(exe)],
                              cwd=str(ROOT),
                              env=dict(os.environ, FAKECC_RT=rt, FAKECC_PKG=str(ROOT),
                                       FAKECC_RTCACHE="0"))
        if proc.returncode != 0:
            print(path.read_text()[:2000], file=sys.stderr)
            return proc.returncode
        proc = subprocess.run([str(exe)])
        if proc.returncode != 0:
            print("swap/memcg fixture exit", proc.returncode, file=sys.stderr)
            return proc.returncode
    print("PASS: real as.c swap PTE codec, memcg failcnt, W^X/ASLR policy toggles")
    return 0


if __name__ == "__main__":
    sys.exit(main())
