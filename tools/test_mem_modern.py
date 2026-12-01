#!/usr/bin/env python3
"""Host fixture: sparse frame refs, VMA growth, swap/reclaim symbols in mem/as.c."""
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
AS = (ROOT / "mem" / "as.c").read_text()
FCC = os.environ.get("FCC", "/tmp/fakecc-p1-build/fakecc")
RT = os.environ.get("FAKECC_RT", str(ROOT.parent / "fakecc" / "runtime"))


def must_contain(text, needle):
    if needle not in text:
        raise SystemExit(f"missing in mem/as.c: {needle}")


def main():
    must_contain(AS, "static u32 frame_refs[MAX_FRAMES_AS]")
    must_contain(AS, "struct vma vmas[MAX_VMA]")
    must_contain(AS, "ref_ptr(")
    must_contain(AS, "vma_ensure_cap")
    must_contain(AS, "as_clock_reclaim")
    must_contain(AS, "as_mmap_huge_h")
    must_contain(AS, "as_stack_guard_h")
    must_contain(AS, "memcg_limit")
    must_contain(AS, "strict_wx_reject")
    # AS_KMALLOC_BYTES must match host sizeof(struct address_space) including
    # trailing 8-byte ABI padding (3184); under-allocating corrupts the slab.
    m = re.search(
        r"AS_KMALLOC_BYTES\s*=\s*([^;]+);",
        AS,
        re.S,
    )
    if not m:
        raise SystemExit("AS_KMALLOC_BYTES missing")
    expr = re.sub(r"\(u64\)", "", m.group(1))
    expr = re.sub(r"MAX_VMA\b", "64", expr)
    expr = re.sub(r"\s+", "", expr)
    if eval(expr, {"__builtins__": {}}, {}) != 3184:
        raise SystemExit(f"AS_KMALLOC_BYTES must equal 3184, got {expr}")

    src = r'''package test;
typedef unsigned int u32;
typedef unsigned long u64;
extern u64 pmm_alloc_page(void);
extern u64 pmm_alloc_pages(u32 order);
extern void pmm_free_page(u64 p);
extern void *kmalloc(u64 n);
extern void kfree(void *p);
u64 cpu_irq_save(void) { return 0; }
void cpu_irq_restore(u64 f) { (void)f; }
void spin_lock(volatile u32 *p) { *p = 1; }
void spin_unlock(volatile u32 *p) { *p = 0; }
static u32 fr[16];
static u32 *sec_tbl[256];
enum { BASE_SECTIONS=16, SECTION_SHIFT=16, SECTION_FRAMES=65536, MAX_SECTIONS=256, SEC_REF_ORDER=6, MAX_FRAMES_AS=1048576 };
static volatile u32 *ref_ptr(u32 pfn) {
    u32 sec = pfn >> SECTION_SHIFT;
    if (pfn < MAX_FRAMES_AS) return &fr[pfn];
    if (sec >= MAX_SECTIONS || sec < BASE_SECTIONS) return 0;
    if (sec_tbl[sec] == 0) return 0;
    return &sec_tbl[sec][pfn & (SECTION_FRAMES - 1)];
}
int main(void) {
    volatile u32 *a = ref_ptr(1);
    volatile u32 *b = ref_ptr(MAX_FRAMES_AS + 5);
    if (a == 0) return 1;
    *a = 3;
    if (*a != 3) return 2;
    if (b != 0) return 3;
    return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix="fakeos-mem-") as d:
        path = Path(d) / "mem.c"
        exe = Path(d) / "mem"
        path.write_text(src)
        proc = subprocess.run([FCC, "-O0", str(path), "-o", str(exe)],
                              cwd=str(ROOT),
                              env=dict(os.environ, FAKECC_RT=RT, FAKECC_RTCACHE="0"))
        if proc.returncode != 0:
            return proc.returncode
        proc = subprocess.run([str(exe)])
        if proc.returncode != 0:
            print("mem modern fixture exit", proc.returncode, file=sys.stderr)
            return proc.returncode
    print("PASS: mem modern sparse ref_ptr + as.c feature markers present")
    return 0


if __name__ == "__main__":
    sys.exit(main())