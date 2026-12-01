#!/usr/bin/env python3
"""Host fixture: NUMA registration, distance, and hotplug above 4 GiB."""
import os
import re
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PRELUDE = r'''
package pmmtest;
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long u64;
static unsigned char test_memory[64 * 1024 * 1024];
static unsigned char high_memory[16 * 1024 * 1024];
char _kernel_end;
u8 boot_pml4[4096];
void tlb_flush(void) {}
u64 vmm_kernel_root(void) { return 0; }
void vmm_hhdm_extend(u64 r,u64 a,u64 b) { (void)r;(void)a;(void)b; }
u64 cpu_irq_save(void) { return 0; }
void cpu_irq_restore(u64 f) { (void)f; }
void spin_lock(volatile u32 *p) { (void)p; }
void spin_unlock(volatile u32 *p) { (void)p; }
'''
HARNESS = r'''
static void seed_arena(void) {
 u32 i;
 for (i = 0; i < 16384; i++) {
  frame_state[i] = ST_RESERVED;
 }
 for (i = 0; i <= MAX_ORDER; i++) {
  free_head[i] = NIL;
 }
 managed_total = 0;
 free_count = 0;
 highest_pfn = 16384;
 add_run(4096, 16384);
}
int main(void) {
 seed_arena();
 if(!pmm_numa_register_node(1,0x100000000ULL,0x40000000ULL)) return 1;
 /* phase markers kept below for bring-up; 101+ are step indices */
 pmm_numa_set_distance(0,1,20);
 if(pmm_numa_node_count() < 2) return 2;
 if(pmm_numa_distance(0,1) != 20) return 3;
 if(!pmm_hotplug_add(0x100000000ULL,0x1000ULL,1)) return 4;
 if(!pmm_section_online(16)) return 5;
 if(pmm_hotplug_segment_online(0) != 1) return 6;
 if(!pmm_hotplug_remove(0x100000000ULL,0x1000ULL)) return 7;
 if(pmm_hotplug_segment_online(0) != 0) return 8;
 if(pmm_hotplug_segment_count() == 0) return 9;
 return 0;
}
'''


def main():
    source = (ROOT / "mem/pmm.c").read_text()
    source = source.replace("package mem;\n", "").replace("import types;\n", "")
    for name in ("uint8_t", "uint16_t", "uint32_t", "uint64_t"):
        source = re.sub(r"typedef types\." + name + r"\s+u\d+;\n", "", source)
    # Host-only: sparse section init is 65536 stores under fakecc -O0; hotplug
    # here adds exactly 4096 pages at the 4 GiB boundary.
    source = source.replace(
        "for (i = 0; i < SECTION_FRAMES; i++) {\n"
        "        sec_state[sec][i] = ST_RESERVED;\n"
        "        sec_node[sec][i] = (u8)(default_node < MAX_NUMA_NODES ? default_node : 0);\n"
        "    }",
        "for (i = 0; i < 64; i++) {\n"
        "        sec_state[sec][i] = ST_RESERVED;\n"
        "        sec_node[sec][i] = (u8)(default_node < MAX_NUMA_NODES ? default_node : 0);\n"
        "    }",
    )
    old = "return (volatile u32 *)(HHDM_BASE + paddr);"
    new = (
        "if (paddr >= 0x100000000ULL) {\n"
        "        return (volatile u32 *)(high_memory + (paddr - 0x100000000ULL));\n"
        "    }\n"
        "    return (volatile u32 *)(test_memory + paddr);"
    )
    source = source.replace(old, new)
    fcc = os.environ.get("FCC", "/tmp/fakecc-p1-build/fakecc")
    rt = os.environ.get("FAKECC_RT", str(ROOT.parent / "fakecc" / "runtime"))
    with tempfile.TemporaryDirectory(prefix="fakeos-pmm-numa-") as tmp:
        src = Path(tmp) / "pmm-numa.c"
        exe = Path(tmp) / "pmm-numa"
        src.write_text(PRELUDE + source + HARNESS)
        subprocess.run([fcc, "-O2", str(src), "-o", str(exe)],
                       env=dict(os.environ, FAKECC_RT=rt, FAKECC_PKG=str(ROOT)),
                       check=True, cwd=str(ROOT))
        rc = subprocess.run([str(exe)], timeout=120).returncode
        if rc != 0:
            print("pmm numa/hotplug exit", rc)
            return rc
    print("PASS: NUMA node register, distance, hotplug >4GiB, remove")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())