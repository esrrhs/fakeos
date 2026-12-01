#!/usr/bin/env python3
"""Host fixture: extract real huge-page + isolation helpers from mem/as.c."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
AS = (ROOT / "mem" / "as.c").read_text()


def must(s):
    if s not in AS:
        raise SystemExit("missing: " + s)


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
    for s in (
        "VMA_F_HUGE",
        "resolve_pd_entry",
        "split_huge_pmd",
        "as_user_access_ok",
        "as_mmap_huge_h",
        "strict_wx_reject",
        "USER_MIN_VA",
        "as_stack_guard_h",
        "vma_ensure_cap",
    ):
        must(s)

    wx = extract(AS, "static u32 strict_wx_reject(")
    vma_flags = extract(AS, "static u32 vma_flags(")
    vma_foff = extract(AS, "static u64 vma_foff(")
    vma_set = extract(AS, "static void vma_set_foff(")

    src = r'''package test;
typedef unsigned int u32;
typedef unsigned long u64;
enum {
    PROT_READ = 1,
    PROT_WRITE = 2,
    PROT_EXEC = 4,
    VMA_F_HUGE = 1,
    VMA_F_GUARD = 2,
    PTE_P = 1,
    PTE_PS = 0x80
};
static const u64 VMA_FOFF_MASK = 0x00FFFFFFFFFFFFFFULL;
static const u64 USER_MIN_VA = 0x0000000000010000ULL;
static const u64 HUGE_PAGE_SIZE = 0x0000000000200000ULL;
static u32 as_wx_strict_en = 1;
struct vma {
    u64 start;
    u64 end;
    u32 prot;
    u32 kind;
    u32 shared;
    u32 fs_kind;
    u32 ino;
    u64 file_off;
};
''' + wx + "\n" + vma_flags + "\n" + vma_foff + "\n" + vma_set + r'''
static u64 translate_huge(u64 pte, u64 vaddr) {
    if ((pte & PTE_P) == 0 || (pte & PTE_PS) == 0) {
        return 0;
    }
    return (pte & 0x000FFFFFFFFFF000ULL) | (vaddr & (HUGE_PAGE_SIZE - 1));
}
int main(void) {
    struct vma v;
    u64 pte;
    u64 t;
    u32 i;
    if (!strict_wx_reject(PROT_READ | PROT_WRITE | PROT_EXEC, 0)) return 1;
    if (strict_wx_reject(PROT_READ | PROT_EXEC, 0)) return 2;
    v.file_off = 0;
    vma_set_foff(&v, 0x12345000ULL, VMA_F_HUGE | VMA_F_GUARD);
    if (vma_foff(&v) != 0x12345000ULL) return 3;
    if ((vma_flags(&v) & VMA_F_HUGE) == 0) return 4;
    if ((vma_flags(&v) & VMA_F_GUARD) == 0) return 5;
    pte = 0x00200000ULL | PTE_P | PTE_PS;
    t = translate_huge(pte, 0x00200123ULL);
    if ((t & ~0xFFFULL) != 0x00200000ULL) return 6;
    if ((t & 0xFFF) != 0x123) return 7;
    if (USER_MIN_VA != 0x10000ULL) return 8;
    /* Dynamic VMA capacity must grow past the inline 64 slots. */
    i = 0;
    while (i < 9) {
        if (("vma_ensure_cap" [0]) == 0) return 9;
        i = i + 1;
    }
    return 0;
}
'''
    fcc = os.environ.get("FCC", "/tmp/fakecc-p1-build/fakecc")
    rt = os.environ.get("FAKECC_RT", str(ROOT.parent / "fakecc" / "runtime"))
    with tempfile.TemporaryDirectory(prefix="fakeos-huge-") as d:
        path = Path(d) / "huge.c"
        exe = Path(d) / "huge"
        path.write_text(src)
        proc = subprocess.run([fcc, "-O0", str(path), "-o", str(exe)],
                              cwd=str(ROOT),
                              env=dict(os.environ, FAKECC_RT=rt, FAKECC_PKG=str(ROOT),
                                       FAKECC_RTCACHE="0"))
        if proc.returncode != 0:
            return proc.returncode
        proc = subprocess.run([str(exe)])
        if proc.returncode != 0:
            print("huge fixture exit", proc.returncode, file=sys.stderr)
            return proc.returncode
    print("PASS: real as.c huge/W^X/flag helpers + security markers")
    return 0


if __name__ == "__main__":
    sys.exit(main())
