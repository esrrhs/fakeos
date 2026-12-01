#!/usr/bin/env python3
"""Host fixture: COW fork must not set NX on a writable-private executable page."""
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
    head_end = AS.index("static u32 ref_add_locked")
    head = AS[AS.index("enum {") : head_end] + extract(AS, "static u32 ref_add_locked")
    funcs = "\n".join(extract(AS, s) for s in (
        "static u64 entry_phys(",
        "static struct vma *find_vma(",
        "static u32 vma_is_shared_at(",
        "static void cow_copy_pt(",
    ))
    src = r'''package test;
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long u64;
static const u64 PAGE_SIZE = 4096;
u64 cpu_irq_save(void) { return 0; }
void cpu_irq_restore(u64 f) { (void)f; }
void spin_lock(volatile u32 *p) { *p = 1; }
void spin_unlock(volatile u32 *p) { *p = 0; }
u64 pmm_alloc_page(void) { return 0; }
u64 pmm_alloc_pages(u32 o) { (void)o; return 0; }
void *kmalloc(u64 n) { (void)n; return 0; }
void kfree(void *p) { (void)p; }
void as_shootdown_range(u64 handle, u64 start, u64 end) {
    (void)handle; (void)start; (void)end;
}
static u32 swap_refs[4096];
''' + head + "\n" + funcs + r'''
static u64 nxbit(u64 e) { return e & (1ULL << 63); }
int main(void) {
    struct address_space as;
    u64 src[512], dst[512], saved;
    u32 i;
    u8 *p = (u8 *)&as;
    for (i = 0; i < sizeof(as); i++) p[i] = 0;
    as.nvma = 1;
    as.vmas[0].start = 0;
    as.vmas[0].end = 0x4000;
    as.vmas[0].shared = 0;
    as.vmas[0].prot = PROT_READ | PROT_WRITE | PROT_EXEC;
    src[0] = 0x1000 | PTE_P | PTE_W | PTE_U;
    src[1] = 0x2000 | PTE_P | PTE_W | PTE_U | (1ULL << 63);
    src[2] = 0x3000 | PTE_P | PTE_U;
    src[3] = 0;
    for (i = 4; i < 512; i++) src[i] = 0;
    for (i = 0; i < 512; i++) dst[i] = 0xdead;
    cow_copy_pt(&as, 0, src, dst);
    if ((src[0] & PTE_W) || nxbit(src[0]) || dst[0] != src[0]) return 1;
    if ((src[0] & PTE_P) == 0 || (src[0] & 0x000FFFFFFFFFF000ULL) != 0x1000) return 2;
    if ((src[1] & PTE_W) || !nxbit(src[1]) || dst[1] != src[1]) return 3;
    if (dst[2] != src[2] || (src[2] & PTE_W) || nxbit(src[2])) return 4;
    if (dst[3] != 0) return 5;
    if (frame_refs[1] != 1 || frame_refs[2] != 1 || frame_refs[3] != 1) return 6;
    saved = src[0];
    as.vmas[0].shared = 1;
    src[0] = 0x1000 | PTE_P | PTE_W | PTE_U;
    cow_copy_pt(&as, 0, src, dst);
    if ((src[0] & PTE_W) == 0 || dst[0] != src[0] || nxbit(src[0])) return 7;
    if (src[0] == saved) return 8;
    return 0;
}
'''
    fcc = os.environ.get("FCC", "/tmp/fakecc-p1-build/fakecc")
    rt = os.environ.get("FAKECC_RT", str(ROOT.parent / "fakecc" / "runtime"))
    with tempfile.TemporaryDirectory(prefix="fakeos-cow-") as d:
        path = Path(d) / "cow.c"
        exe = Path(d) / "cow"
        path.write_text(src)
        proc = subprocess.run([fcc, "-O0", str(path), "-o", str(exe)],
                              cwd=str(ROOT),
                              env=dict(os.environ, FAKECC_RT=rt, FAKECC_RTCACHE="0"))
        if proc.returncode != 0:
            return proc.returncode
        proc = subprocess.run([str(exe)])
        if proc.returncode != 0:
            print("cow fixture exit", proc.returncode, file=sys.stderr)
            return proc.returncode
    print("PASS: COW demotion clears PTE_W and keeps NX; shared mappings stay writable")
    return 0


if __name__ == "__main__":
    sys.exit(main())
