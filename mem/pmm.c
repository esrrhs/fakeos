package mem;
import types;

typedef types.uint8_t  u8;
typedef types.uint16_t u16;
typedef types.uint32_t u32;
typedef types.uint64_t u64;

extern void tlb_flush(void);

/* Kernel image end (high-half VMA); physical end = VMA - KERNEL_VMA. */
extern char _kernel_end;

/* Boot PML4 physical base lives in .boot.bss at a low VMA equal to its
 * physical address, so &boot_pml4 is already the frame number 0x102000. */
extern u8 boot_pml4[];

/* Same-package VMM helpers (mem/vmm.c). */
extern u64 vmm_kernel_root(void);
extern void vmm_hhdm_extend(u64 root, u64 start_pa, u64 end_pa);

/* Shared allocator state is protected across CPUs and local IRQ preemption.
 * Lock ordering: heap_lock -> pmm_lock. Neither path sleeps. */
extern u64 cpu_irq_save(void);
extern void cpu_irq_restore(u64 flags);
extern void spin_lock(volatile u32 *lock);
extern void spin_unlock(volatile u32 *lock);
static volatile u32 pmm_lock;

/* Optional CPU->NUMA node hook installed by the scheduler/SMP layer. */
u32 (*pmm_cpu_node_hook)(void) = 0;

/* ---------------------------------------------------------------------------
 * Constants: multi-node NUMA buddy + sparse dynamic frame metadata + hotplug
 * ------------------------------------------------------------------------- */

static const u64 HHDM_BASE      = 0xFFFF800000000000ULL;
static const u64 KERNEL_VMA     = 0xFFFFFFFF80000000ULL;
static const u64 PAGE_SIZE      = 4096;
static const u64 KERNEL_LMA     = 0x00100000;     /* Kernel loads at 1 MiB   */
static const u64 BOOT_WINDOW    = 0x40000000;     /* Static HHDM covers 1 GiB */
static const u64 BASE_PHYS_LIMIT = 0x100000000ULL; /* Static metadata: 4 GiB */
static const u64 MAX_PHYS       = 0x1000000000ULL; /* Sparse hotplug: 64 GiB */

/* Buddy geometry: orders 0..12 => blocks of 4 KiB .. 16 MiB (4096 frames).
 * Sparse sections: 256 sections of 256 MiB (65536 frames) = 64 GiB ceiling. */
enum {
    MAX_ORDER        = 12,
    MAX_FRAMES       = 1048576,          /* Static first 4 GiB (sections 0..15) */
    SECTION_SHIFT    = 16,               /* 65536 frames = 256 MiB per section  */
    SECTION_FRAMES   = 65536,
    BASE_SECTIONS    = 16,               /* 16 * 256 MiB = 4 GiB static         */
    MAX_SECTIONS     = 256,              /* 256 * 256 MiB = 64 GiB dynamic      */
    SEC_META_ORDER   = 5,                /* 32 pages = 128 KiB (state + node)   */
    MAX_NUMA_NODES   = 8,
    MAX_HOTPLUG_SEGS = 32,
    NIL              = 0xFFFFFFFF,
    ST_RESERVED      = 0xFF,             /* Hole, BIOS/device range or offline  */
    ST_AVAIL         = 0xFC,             /* RAM available, not yet handed out   */
    ST_INTERIOR      = 0xFD,             /* Non-head frame of a free block      */
    ST_ALLOCATED     = 0xFE,             /* Head frame of an allocated block    */
    MAX_REGIONS      = 32
};

/* ---------------------------------------------------------------------------
 * Allocator state
 * ------------------------------------------------------------------------- */

/* Static metadata for [0, 4 GiB); higher physical sections allocate their
 * 64 KiB state + 64 KiB node tables dynamically from already-online RAM. */
static u8 frame_state[MAX_FRAMES];
static u8 frame_node_base[MAX_FRAMES];
static u8 frame_exec_bmp[MAX_FRAMES / 8];
static u8 *sec_state[MAX_SECTIONS];
static u8 *sec_node[MAX_SECTIONS];
static u64 sec_meta_phys[MAX_SECTIONS];

/* Per-NUMA-node free list heads per order (PFN, NIL when empty), plus node 0
 * alias `free_head` so single-node paths and diagnostics stay direct. */
static u32 node_free_head[MAX_NUMA_NODES][MAX_ORDER + 1];
static u32 free_head[MAX_ORDER + 1];

static u64 node_managed[MAX_NUMA_NODES];
static u64 node_free[MAX_NUMA_NODES];
static u64 node_base_pa[MAX_NUMA_NODES];
static u64 node_end_pa[MAX_NUMA_NODES];
static u8  node_online[MAX_NUMA_NODES];
static u8  numa_dist[MAX_NUMA_NODES][MAX_NUMA_NODES];
static u32 numa_node_cnt = 1;

static u64 managed_total;             /* Frames the allocator owns          */
static u64 free_count;                /* Free frames across all orders      */
static u32 highest_pfn;               /* One past highest tracked frame      */

/* Runtime hotplug segment registry. */
static u64 hp_base[MAX_HOTPLUG_SEGS];
static u64 hp_len[MAX_HOTPLUG_SEGS];
static u32 hp_node[MAX_HOTPLUG_SEGS];
static u32 hp_online_flag[MAX_HOTPLUG_SEGS];
static u32 hp_count;

/* Multiboot memory map snapshot (for diagnostics). */
static u64 region_base[MAX_REGIONS];
static u64 region_len[MAX_REGIONS];
static u32 region_type[MAX_REGIONS];
static u32 region_count;

/* ---------------------------------------------------------------------------
 * Raw physical memory access through HHDM
 * ------------------------------------------------------------------------- */

static volatile u32 *phys32(u64 paddr) {
    return (volatile u32 *)(HHDM_BASE + paddr);
}

static u32 rd32(u64 paddr) {
    return *phys32(paddr);
}

static u64 rd64(u64 paddr) {
    return (u64)rd32(paddr) | ((u64)rd32(paddr + 4) << 32);
}

static u32 list_next(u32 pfn) {
    return *phys32((u64)pfn * PAGE_SIZE);
}

static void list_set_next(u32 pfn, u32 next) {
    *phys32((u64)pfn * PAGE_SIZE) = next;
}

u64 pmm_phys_to_virt(u64 paddr) {
    return HHDM_BASE + paddr;
}

/* ---------------------------------------------------------------------------
 * Sparse section metadata helpers
 * ------------------------------------------------------------------------- */

static void sync_node0_heads(void) {
    u32 o;
    for (o = 0; o <= MAX_ORDER; o++) {
        free_head[o] = node_free_head[0][o];
    }
}

static void bind_base_sections_if_needed(void) {
    u32 s;
    if (sec_state[0] != 0) {
        return;
    }
    for (s = 0; s < BASE_SECTIONS; s++) {
        sec_state[s] = &frame_state[s * SECTION_FRAMES];
        sec_node[s] = &frame_node_base[s * SECTION_FRAMES];
    }
    if (!node_online[0]) {
        u32 a;
        u32 b;
        node_online[0] = 1;
        numa_node_cnt = 1;
        for (a = 0; a < MAX_NUMA_NODES; a++) {
            for (b = 0; b < MAX_NUMA_NODES; b++) {
                numa_dist[a][b] = (u8)(a == b ? 10 : 20);
            }
        }
    }
}

static int pfn_meta_present(u32 pfn) {
    u32 sec = pfn >> SECTION_SHIFT;
    bind_base_sections_if_needed();
    if (sec >= MAX_SECTIONS) {
        return 0;
    }
    return sec_state[sec] != 0;
}

static u8 pfn_get_state(u32 pfn) {
    u32 sec = pfn >> SECTION_SHIFT;
    bind_base_sections_if_needed();
    if (sec >= MAX_SECTIONS || sec_state[sec] == 0) {
        return ST_RESERVED;
    }
    return sec_state[sec][pfn & (SECTION_FRAMES - 1)];
}

static void pfn_set_state(u32 pfn, u8 st) {
    u32 sec = pfn >> SECTION_SHIFT;
    bind_base_sections_if_needed();
    if (sec >= MAX_SECTIONS || sec_state[sec] == 0) {
        return;
    }
    sec_state[sec][pfn & (SECTION_FRAMES - 1)] = st;
}

static u32 pfn_get_node(u32 pfn) {
    u32 sec = pfn >> SECTION_SHIFT;
    u32 n;
    bind_base_sections_if_needed();
    if (sec >= MAX_SECTIONS || sec_node[sec] == 0) {
        return 0;
    }
    n = (u32)sec_node[sec][pfn & (SECTION_FRAMES - 1)];
    return n < MAX_NUMA_NODES ? n : 0;
}

static void pfn_set_node(u32 pfn, u32 node) {
    u32 sec = pfn >> SECTION_SHIFT;
    bind_base_sections_if_needed();
    if (sec >= MAX_SECTIONS || sec_node[sec] == 0) {
        return;
    }
    sec_node[sec][pfn & (SECTION_FRAMES - 1)] =
        (u8)(node < MAX_NUMA_NODES ? node : 0);
}

static u64 pmm_alloc_pages_node_unlocked(u32 order, u32 pref_node);

/* Ensure sparse metadata exists for section `sec` (requires pmm_lock). */
static int ensure_section_locked(u32 sec, u32 default_node) {
    u64 meta_pa;
    u8 *base;
    u32 i;
    bind_base_sections_if_needed();
    if (sec >= MAX_SECTIONS) {
        return 0;
    }
    if (sec_state[sec] != 0) {
        return 1;
    }
    meta_pa = pmm_alloc_pages_node_unlocked(SEC_META_ORDER, 0);
    if (meta_pa == 0) {
        return 0;
    }
    base = (u8 *)phys32(meta_pa);
    sec_meta_phys[sec] = meta_pa;
    sec_state[sec] = base;
    sec_node[sec] = base + SECTION_FRAMES;
    for (i = 0; i < SECTION_FRAMES; i++) {
        sec_state[sec][i] = ST_RESERVED;
        sec_node[sec][i] = (u8)(default_node < MAX_NUMA_NODES ? default_node : 0);
    }
    return 1;
}

/* ---------------------------------------------------------------------------
 * Address-ordered intrusive per-node free lists
 * ------------------------------------------------------------------------- */

static u32 node_head_get(u32 node, u32 order) {
    if (node == 0 && node_free_head[0][order] != free_head[order]) {
        node_free_head[0][order] = free_head[order];
    }
    return node_free_head[node][order];
}

static void node_head_set(u32 node, u32 order, u32 pfn) {
    node_free_head[node][order] = pfn;
    if (node == 0) {
        free_head[order] = pfn;
    }
}

static void list_insert_sorted_node(u32 node, u32 order, u32 pfn) {
    u32 head = node_head_get(node, order);
    if (head == NIL || pfn < head) {
        list_set_next(pfn, head);
        node_head_set(node, order, pfn);
        return;
    }
    u32 cur = head;
    for (;;) {
        u32 nx = list_next(cur);
        if (nx == NIL || pfn < nx) {
            list_set_next(pfn, nx);
            list_set_next(cur, pfn);
            return;
        }
        cur = nx;
    }
}

static void list_remove_node(u32 node, u32 order, u32 pfn) {
    u32 cur = node_head_get(node, order);
    if (cur == pfn) {
        node_head_set(node, order, list_next(cur));
        return;
    }
    while (cur != NIL) {
        u32 nx = list_next(cur);
        if (nx == pfn) {
            list_set_next(cur, list_next(nx));
            return;
        }
        cur = nx;
    }
}

static u32 list_pop_node(u32 node, u32 order) {
    u32 pfn = node_head_get(node, order);
    if (pfn != NIL) {
        node_head_set(node, order, list_next(pfn));
    }
    return pfn;
}

/* Legacy helpers acting on node 0 for existing unit-test harnesses. */
static void list_insert_sorted(u32 order, u32 pfn) {
    list_insert_sorted_node(pfn_get_node(pfn), order, pfn);
}

static void list_remove(u32 order, u32 pfn) {
    list_remove_node(pfn_get_node(pfn), order, pfn);
}

static u32 list_pop(u32 order) {
    return list_pop_node(0, order);
}

/* ---------------------------------------------------------------------------
 * NUMA topology lookup
 * ------------------------------------------------------------------------- */

static u32 lookup_node_for_pa(u64 paddr) {
    u32 n;
    for (n = 0; n < MAX_NUMA_NODES; n++) {
        if (node_online[n] && node_end_pa[n] > node_base_pa[n]
            && paddr >= node_base_pa[n] && paddr < node_end_pa[n]) {
            return n;
        }
    }
    return 0;
}

static u32 current_preferred_node(void) {
    u32 n = 0;
    if (pmm_cpu_node_hook != 0) {
        n = pmm_cpu_node_hook();
    }
    if (n >= MAX_NUMA_NODES || !node_online[n]) {
        return 0;
    }
    return n;
}

/* ---------------------------------------------------------------------------
 * Buddy core
 * ------------------------------------------------------------------------- */

static void add_run_node(u32 start, u32 end, u32 node) {
    u32 pfn = start;
    if (node >= MAX_NUMA_NODES) node = 0;
    bind_base_sections_if_needed();
    if (!node_online[node]) {
        node_online[node] = 1;
        if (node + 1 > numa_node_cnt) {
            numa_node_cnt = node + 1;
        }
    }
    if (end > highest_pfn) {
        highest_pfn = end;
    }
    while (pfn < end) {
        u32 remaining = end - pfn;
        u32 order = 0;
        u32 o;
        for (o = 0; o <= MAX_ORDER; o++) {
            u32 block = (u32)1 << o;
            if (block > remaining) break;
            if ((pfn & (block - 1)) != 0) break;
            order = o;
        }
        u32 block = (u32)1 << order;
        pfn_set_state(pfn, (u8)order);
        pfn_set_node(pfn, node);
        u32 k;
        for (k = 1; k < block; k++) {
            pfn_set_state(pfn + k, ST_INTERIOR);
            pfn_set_node(pfn + k, node);
        }
        list_insert_sorted_node(node, order, pfn);
        managed_total += block;
        free_count += block;
        node_managed[node] += block;
        node_free[node] += block;
        pfn += block;
    }
}

/* Hand one naturally-aligned contiguous run [start,end) to node 0 (or the
 * configured NUMA range covering `start`). */
static void add_run(u32 start, u32 end) {
    u32 pfn = start;
    bind_base_sections_if_needed();
    /* Sync test harnesses that clear free_head[] / counters directly. */
    if (managed_total == 0 && free_count == 0) {
        u32 n;
        u32 o;
        for (n = 0; n < MAX_NUMA_NODES; n++) {
            node_managed[n] = 0;
            node_free[n] = 0;
            if (n == 0) {
                for (o = 0; o <= MAX_ORDER; o++) {
                    node_free_head[0][o] = free_head[o];
                }
            } else {
                for (o = 0; o <= MAX_ORDER; o++) {
                    node_free_head[n][o] = NIL;
                }
            }
        }
    }
    while (pfn < end) {
        u32 node = lookup_node_for_pa((u64)pfn * PAGE_SIZE);
        u32 run_end = end;
        if (node_online[node] && node_end_pa[node] > node_base_pa[node]) {
            u32 lim = (u32)(node_end_pa[node] / PAGE_SIZE);
            if (lim > pfn && lim < run_end) {
                run_end = lim;
            }
        }
        add_run_node(pfn, run_end, node);
        pfn = run_end;
    }
}

static u64 alloc_from_single_node_unlocked(u32 node, u32 order) {
    u32 fit = order;
    while (fit <= MAX_ORDER && node_head_get(node, fit) == NIL) {
        fit++;
    }
    if (fit > MAX_ORDER) {
        return 0;
    }

    u32 pfn = list_pop_node(node, fit);
    while (fit > order) {
        fit--;
        u32 buddy = pfn + ((u32)1 << fit);
        pfn_set_state(buddy, (u8)fit);
        pfn_set_node(buddy, node);
        list_insert_sorted_node(node, fit, buddy);
    }

    free_count -= (u64)1 << order;
    if (node_free[node] >= ((u64)1 << order)) {
        node_free[node] -= (u64)1 << order;
    } else {
        node_free[node] = 0;
    }
    pfn_set_state(pfn, ST_ALLOCATED);
    return (u64)pfn * PAGE_SIZE;
}

/* Allocate on `pref_node` first, then fall back across online nodes in
 * ascending NUMA distance order (ties broken by lower node ID). */
static u64 pmm_alloc_pages_node_unlocked(u32 order, u32 pref_node) {
    u32 tried = 0;
    u64 pa;
    bind_base_sections_if_needed();
    if (order > MAX_ORDER) {
        return 0;
    }
    if (pref_node >= MAX_NUMA_NODES || !node_online[pref_node]) {
        pref_node = 0;
    }
    pa = alloc_from_single_node_unlocked(pref_node, order);
    if (pa != 0) {
        return pa;
    }
    tried |= (1u << pref_node);

    for (;;) {
        u32 best = MAX_NUMA_NODES;
        u32 best_d = 0xFFFFFFFFu;
        u32 n;
        for (n = 0; n < MAX_NUMA_NODES; n++) {
            if ((tried & (1u << n)) != 0 || !node_online[n]) {
                continue;
            }
            if ((u32)numa_dist[pref_node][n] < best_d) {
                best_d = (u32)numa_dist[pref_node][n];
                best = n;
            }
        }
        if (best >= MAX_NUMA_NODES) {
            return 0;
        }
        tried |= (1u << best);
        pa = alloc_from_single_node_unlocked(best, order);
        if (pa != 0) {
            return pa;
        }
    }
}

static u64 pmm_alloc_pages_unlocked(u32 order) {
    return pmm_alloc_pages_node_unlocked(order, current_preferred_node());
}

/* Mark physical frames that have been mapped executable in user space.
 * When a previously-executable frame is later reallocated (for example as a
 * kernel stack or slab page), QEMU TCG may still hold translated blocks on
 * portions of the frame; overwriting that 4 KiB page once invalidates all
 * stale translations without paying any cost on non-executable frames. */
void pmm_mark_exec(u64 paddr, u32 order) {
    u64 flags;
    u32 pfn;
    u32 count;
    u32 i;
    if (order > MAX_ORDER || paddr >= MAX_PHYS) {
        return;
    }
    pfn = (u32)(paddr / PAGE_SIZE);
    if (pfn >= MAX_FRAMES) {
        return;
    }
    count = (u32)1 << order;
    if (pfn + count > MAX_FRAMES) {
        count = MAX_FRAMES - pfn;
    }
    flags = cpu_irq_save();
    spin_lock(&pmm_lock);
    for (i = 0; i < count; i++) {
        u32 f = pfn + i;
        frame_exec_bmp[f >> 3] |= (u8)(1u << (f & 7));
    }
    spin_unlock(&pmm_lock);
    cpu_irq_restore(flags);
}

static u32 pmm_has_exec_range_locked(u64 pa, u32 order) {
    u32 pfn;
    u32 count;
    u32 i;
    if (pa == 0 || order > MAX_ORDER) {
        return 0;
    }
    pfn = (u32)(pa / PAGE_SIZE);
    if (pfn >= MAX_FRAMES) {
        return 0;
    }
    count = (u32)1 << order;
    if (pfn + count > MAX_FRAMES) {
        count = MAX_FRAMES - pfn;
    }
    for (i = 0; i < count; i++) {
        u32 f = pfn + i;
        if ((frame_exec_bmp[f >> 3] & (u8)(1u << (f & 7))) != 0) {
            return 1;
        }
    }
    return 0;
}

static void pmm_discard_exec_pages(u64 pa, u32 order) {
    u32 pfn;
    u32 count;
    u32 i;
    if (pa == 0 || order > MAX_ORDER) {
        return;
    }
    pfn = (u32)(pa / PAGE_SIZE);
    if (pfn >= MAX_FRAMES) {
        return;
    }
    count = (u32)1 << order;
    if (pfn + count > MAX_FRAMES) {
        count = MAX_FRAMES - pfn;
    }
    for (i = 0; i < count; i++) {
        u32 f = pfn + i;
        u8 mask = (u8)(1u << (f & 7));
        u32 dirty = 0;
        u64 flags = cpu_irq_save();
        spin_lock(&pmm_lock);
        if ((frame_exec_bmp[f >> 3] & mask) != 0) {
            frame_exec_bmp[f >> 3] &= (u8)~mask;
            dirty = 1;
        }
        spin_unlock(&pmm_lock);
        cpu_irq_restore(flags);
        if (dirty != 0) {
            volatile u64 *p = (volatile u64 *)phys32(pa + ((u64)i * PAGE_SIZE));
            u32 n;
            for (n = 0; n < PAGE_SIZE / 8; n++) {
                p[n] = 0;
            }
        }
    }
}

u64 pmm_alloc_pages_node(u32 order, u32 node) {
    u64 flags = cpu_irq_save();
    u64 result;
    u32 had_exec;
    spin_lock(&pmm_lock);
    result = pmm_alloc_pages_node_unlocked(order, node);
    had_exec = pmm_has_exec_range_locked(result, order);
    spin_unlock(&pmm_lock);
    cpu_irq_restore(flags);
    if (had_exec != 0) {
        pmm_discard_exec_pages(result, order);
    }
    return result;
}

u64 pmm_alloc_page_node(u32 node) {
    return pmm_alloc_pages_node(0, node);
}

u64 pmm_alloc_pages(u32 order) {
    u64 flags = cpu_irq_save();
    u64 result;
    u32 had_exec;
    spin_lock(&pmm_lock);
    result = pmm_alloc_pages_unlocked(order);
    had_exec = pmm_has_exec_range_locked(result, order);
    spin_unlock(&pmm_lock);
    cpu_irq_restore(flags);
    if (had_exec != 0) {
        pmm_discard_exec_pages(result, order);
    }
    return result;
}

static volatile u32 pmm_trace;
u64 pmm_alloc_page(void) {
    return pmm_alloc_pages(0);
}

static int block_is_free_head(u32 pfn) {
    u8 st = pfn_get_state(pfn);
    return st <= MAX_ORDER;
}

static void pmm_free_pages_unlocked(u64 paddr, u32 order) {
    if (order > MAX_ORDER) {
        return;
    }
    if (paddr >= MAX_PHYS) {
        return;
    }
    u32 pfn = (u32)(paddr / PAGE_SIZE);
    if (!pfn_meta_present(pfn)) {
        return;
    }
    /* Only a currently allocated block head may be released. Interior frames
     * and double frees are rejected to keep the free-set invariant. */
    if (pfn_get_state(pfn) != ST_ALLOCATED) {
        return;
    }

    u32 node = pfn_get_node(pfn);
    pfn_set_state(pfn, (u8)order);
    free_count += (u64)1 << order;
    node_free[node] += (u64)1 << order;

    /* Merge with an identically-sized free buddy ON THE SAME NUMA NODE. */
    while (order < MAX_ORDER) {
        u32 buddy = pfn ^ ((u32)1 << order);
        u32 span = (u32)1 << (order + 1);
        if (buddy >= highest_pfn) break;
        if (!pfn_meta_present(buddy)) break;
        if (pfn_get_node(buddy) != node) break;
        if (pfn_get_state(buddy) != (u8)order) break;
        u32 base = buddy < pfn ? buddy : pfn;
        if ((base & (span - 1)) != 0) break;

        list_remove_node(node, order, buddy);
        pfn_set_state(base + ((u32)1 << order), ST_INTERIOR);
        pfn = base;
        order++;
        pfn_set_state(pfn, (u8)order);
    }

    list_insert_sorted_node(node, order, pfn);
}

void pmm_free_pages(u64 paddr, u32 order) {
    u64 flags = cpu_irq_save();
    spin_lock(&pmm_lock);
    pmm_free_pages_unlocked(paddr, order);
    spin_unlock(&pmm_lock);
    cpu_irq_restore(flags);
}

void pmm_free_page(u64 paddr) {
    pmm_free_pages(paddr, 0);
}

/* ---------------------------------------------------------------------------
 * NUMA configuration & runtime physical memory hotplug (online / offline)
 * ------------------------------------------------------------------------- */

int pmm_numa_register_node(u32 node, u64 base_pa, u64 len) {
    u64 flags;
    if (node >= MAX_NUMA_NODES || len == 0) {
        return 0;
    }
    if (base_pa + len < base_pa || base_pa + len > MAX_PHYS) {
        return 0;
    }
    flags = cpu_irq_save();
    spin_lock(&pmm_lock);
    bind_base_sections_if_needed();
    node_base_pa[node] = base_pa & ~(PAGE_SIZE - 1);
    node_end_pa[node] = (base_pa + len) & ~(PAGE_SIZE - 1);
    node_online[node] = 1;
    if (node + 1 > numa_node_cnt) {
        numa_node_cnt = node + 1;
    }
    /* Reassign any already-free blocks lying inside [node_base_pa, node_end_pa)
     * from their previous node to `node`. */
    {
        u32 pfn0 = (u32)(node_base_pa[node] / PAGE_SIZE);
        u32 pfn1 = (u32)(node_end_pa[node] / PAGE_SIZE);
        u32 pfn = pfn0;
        if (pfn1 > highest_pfn) pfn1 = highest_pfn;
        while (pfn < pfn1) {
            if (!pfn_meta_present(pfn)) {
                pfn = ((pfn >> SECTION_SHIFT) + 1) << SECTION_SHIFT;
                continue;
            }
            u8 st = pfn_get_state(pfn);
            if (st <= MAX_ORDER) {
                u32 blk = (u32)1 << st;
                u32 old_node = pfn_get_node(pfn);
                if (old_node != node && pfn + blk <= pfn1) {
                    u32 k;
                    list_remove_node(old_node, st, pfn);
                    if (node_managed[old_node] >= blk) node_managed[old_node] -= blk;
                    if (node_free[old_node] >= blk) node_free[old_node] -= blk;
                    for (k = 0; k < blk; k++) {
                        pfn_set_node(pfn + k, node);
                    }
                    node_managed[node] += blk;
                    node_free[node] += blk;
                    list_insert_sorted_node(node, st, pfn);
                }
                pfn += blk;
                continue;
            }
            pfn++;
        }
    }
    spin_unlock(&pmm_lock);
    cpu_irq_restore(flags);
    return 1;
}

void pmm_numa_set_distance(u32 src_node, u32 dst_node, u32 dist) {
    u64 flags;
    if (src_node >= MAX_NUMA_NODES || dst_node >= MAX_NUMA_NODES) {
        return;
    }
    if (dist == 0) dist = 10;
    if (dist > 255) dist = 255;
    flags = cpu_irq_save();
    spin_lock(&pmm_lock);
    bind_base_sections_if_needed();
    numa_dist[src_node][dst_node] = (u8)dist;
    spin_unlock(&pmm_lock);
    cpu_irq_restore(flags);
}

u32 pmm_numa_distance(u32 src_node, u32 dst_node) {
    bind_base_sections_if_needed();
    if (src_node >= MAX_NUMA_NODES || dst_node >= MAX_NUMA_NODES) {
        return 255;
    }
    return (u32)numa_dist[src_node][dst_node];
}

u32 pmm_numa_node_count(void) {
    bind_base_sections_if_needed();
    return numa_node_cnt;
}

u64 pmm_numa_free_pages(u32 node) {
    if (node >= MAX_NUMA_NODES) return 0;
    return node_free[node];
}

u64 pmm_numa_total_pages(u32 node) {
    if (node >= MAX_NUMA_NODES) return 0;
    return node_managed[node];
}

u32 pmm_page_node(u64 paddr) {
    if (paddr >= MAX_PHYS) return 0;
    return pfn_get_node((u32)(paddr / PAGE_SIZE));
}

/* Split any free block that starts strictly before `target_pfn` and covers it,
 * or starts at `target_pfn` and extends beyond `limit_end`, so `[pfn0, pfn1)`
 * becomes an exact set of self-contained free blocks. Requires pmm_lock. */
static int isolate_boundary_locked(u32 boundary_pfn) {
    u32 o;
    for (o = MAX_ORDER; o > 0; o--) {
        u32 block = (u32)1 << o;
        u32 base = boundary_pfn & ~(block - 1);
        if (base == boundary_pfn) {
            continue;
        }
        if (!pfn_meta_present(base)) {
            continue;
        }
        if (pfn_get_state(base) == (u8)o) {
            u32 node = pfn_get_node(base);
            u32 half = (u32)1 << (o - 1);
            u32 right = base + half;
            list_remove_node(node, o, base);
            pfn_set_state(base, (u8)(o - 1));
            pfn_set_state(right, (u8)(o - 1));
            list_insert_sorted_node(node, o - 1, base);
            list_insert_sorted_node(node, o - 1, right);
        }
    }
    return 1;
}

/* Bring physical RAM range [base_pa, base_pa + len) online on `node`.
 * Extends the HHDM direct map when above BOOT_WINDOW, allocates sparse section
 * metadata when above 4 GiB, verifies no frame in the range is already online,
 * and hands the pages to the node's buddy lists. Returns 1 on success. */
int pmm_hotplug_add(u64 base_pa, u64 len, u32 node) {
    u64 start;
    u64 end;
    u32 pfn0;
    u32 pfn1;
    u32 sec0;
    u32 sec1;
    u32 s;
    u32 pfn;
    u64 flags;

    if (node >= MAX_NUMA_NODES || len < PAGE_SIZE) {
        return 0;
    }
    start = (base_pa + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (base_pa + len < base_pa) {
        return 0;
    }
    end = (base_pa + len) & ~(PAGE_SIZE - 1);
    if (end <= start || end > MAX_PHYS || start < KERNEL_LMA) {
        return 0;
    }
    if (end > BOOT_WINDOW) {
        u64 ext_lo = start < BOOT_WINDOW ? BOOT_WINDOW : start;
        u64 root = vmm_kernel_root();
        if (root != 0) {
            vmm_hhdm_extend(root, ext_lo, end);
        }
    }

    pfn0 = (u32)(start / PAGE_SIZE);
    pfn1 = (u32)(end / PAGE_SIZE);
    sec0 = pfn0 >> SECTION_SHIFT;
    sec1 = (pfn1 - 1) >> SECTION_SHIFT;

    flags = cpu_irq_save();
    spin_lock(&pmm_lock);
    bind_base_sections_if_needed();

    for (s = sec0; s <= sec1; s++) {
        if (!ensure_section_locked(s, node)) {
            spin_unlock(&pmm_lock);
            cpu_irq_restore(flags);
            return 0;
        }
    }
    /* Reject overlapping already-online/allocated frames. */
    for (pfn = pfn0; pfn < pfn1; pfn++) {
        if (pfn_get_state(pfn) != ST_RESERVED) {
            spin_unlock(&pmm_lock);
            cpu_irq_restore(flags);
            return 0;
        }
    }

    add_run_node(pfn0, pfn1, node);

    /* Record in hotplug registry (reuse matching offline slot if present). */
    {
        u32 idx = MAX_HOTPLUG_SEGS;
        u32 i;
        for (i = 0; i < hp_count; i++) {
            if (!hp_online_flag[i] && hp_base[i] == start && hp_len[i] == end - start) {
                idx = i;
                break;
            }
        }
        if (idx == MAX_HOTPLUG_SEGS && hp_count < MAX_HOTPLUG_SEGS) {
            idx = hp_count++;
        }
        if (idx < MAX_HOTPLUG_SEGS) {
            hp_base[idx] = start;
            hp_len[idx] = end - start;
            hp_node[idx] = node;
            hp_online_flag[idx] = 1;
        }
    }

    spin_unlock(&pmm_lock);
    cpu_irq_restore(flags);
    return 1;
}

/* Take physical RAM range [base_pa, base_pa + len) offline.
 * Fails atomically (leaving all buddy lists intact) if ANY page in the range
 * is currently allocated or reserved. Otherwise isolates buddy boundaries,
 * unlinks every free block inside the range, marks frames ST_RESERVED, and
 * decrements total/free counters. Returns 1 on success, 0 if busy/invalid. */
int pmm_hotplug_remove(u64 base_pa, u64 len) {
    u64 start;
    u64 end;
    u32 pfn0;
    u32 pfn1;
    u32 pfn;
    u64 flags;

    if (len < PAGE_SIZE || base_pa + len < base_pa) {
        return 0;
    }
    start = (base_pa + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    end = (base_pa + len) & ~(PAGE_SIZE - 1);
    if (end <= start || end > MAX_PHYS) {
        return 0;
    }
    pfn0 = (u32)(start / PAGE_SIZE);
    pfn1 = (u32)(end / PAGE_SIZE);

    flags = cpu_irq_save();
    spin_lock(&pmm_lock);
    bind_base_sections_if_needed();

    if (pfn1 > highest_pfn) {
        spin_unlock(&pmm_lock);
        cpu_irq_restore(flags);
        return 0;
    }

    /* Split any free buddy block straddling pfn0 or pfn1 first; splitting
     * preserves free_count and keeps every page free if we abort below. */
    isolate_boundary_locked(pfn0);
    isolate_boundary_locked(pfn1);

    /* Validate every frame in [pfn0, pfn1) belongs to a free buddy block
     * wholly contained inside [pfn0, pfn1). */
    pfn = pfn0;
    while (pfn < pfn1) {
        if (!pfn_meta_present(pfn)) {
            spin_unlock(&pmm_lock);
            cpu_irq_restore(flags);
            return 0;
        }
        u8 st = pfn_get_state(pfn);
        if (st > MAX_ORDER) {
            /* ST_ALLOCATED, ST_RESERVED, or unexpected ST_INTERIOR */
            spin_unlock(&pmm_lock);
            cpu_irq_restore(flags);
            return 0;
        }
        u32 blk = (u32)1 << st;
        if (pfn + blk > pfn1) {
            spin_unlock(&pmm_lock);
            cpu_irq_restore(flags);
            return 0;
        }
        pfn += blk;
    }

    /* Commit offline: remove every free block and mark frames ST_RESERVED. */
    pfn = pfn0;
    while (pfn < pfn1) {
        u8 st = pfn_get_state(pfn);
        u32 blk = (u32)1 << st;
        u32 node = pfn_get_node(pfn);
        u32 k;
        list_remove_node(node, st, pfn);
        for (k = 0; k < blk; k++) {
            pfn_set_state(pfn + k, ST_RESERVED);
        }
        if (managed_total >= blk) managed_total -= blk;
        if (free_count >= blk) free_count -= blk;
        if (node_managed[node] >= blk) node_managed[node] -= blk;
        if (node_free[node] >= blk) node_free[node] -= blk;
        pfn += blk;
    }

    {
        u32 i;
        for (i = 0; i < hp_count; i++) {
            if (hp_online_flag[i] && hp_base[i] == start && hp_len[i] == end - start) {
                hp_online_flag[i] = 0;
            }
        }
    }

    spin_unlock(&pmm_lock);
    cpu_irq_restore(flags);
    return 1;
}

u32 pmm_hotplug_segment_count(void) {
    return hp_count;
}

u32 pmm_hotplug_segment_online(u32 idx) {
    if (idx >= hp_count) return 0;
    return hp_online_flag[idx];
}

u32 pmm_section_online(u32 sec) {
    bind_base_sections_if_needed();
    if (sec >= MAX_SECTIONS) return 0;
    return sec_state[sec] != 0 ? 1 : 0;
}

u32 pmm_tracked_pfns(void) {
    return highest_pfn;
}

/* ---------------------------------------------------------------------------
 * Multiboot 1 memory map parsing
 * ------------------------------------------------------------------------- */

static void record_region(u64 base, u64 length, u32 type) {
    if (region_count >= MAX_REGIONS) {
        return;
    }
    region_base[region_count] = base;
    region_len[region_count] = length;
    region_type[region_count] = type;
    region_count++;
}

static void parse_mb1(u64 mbi_paddr) {
    u8 *mbi = (u8 *)(HHDM_BASE + mbi_paddr);
    u32 flags = *(volatile u32 *)(mbi + 0);

    if (flags & (1u << 6)) {
        u32 mmap_len  = *(volatile u32 *)(mbi + 44);
        u32 mmap_addr = *(volatile u32 *)(mbi + 48);
        u32 cur = mmap_addr;
        u32 end = mmap_addr + mmap_len;
        while (cur < end) {
            u32 size   = rd32(cur);
            u64 base   = rd64(cur + 4);
            u64 length = rd64(cur + 12);
            u32 type   = rd32(cur + 20);
            record_region(base, length, type);
            if (size == 0) break;
            cur += size + 4;
        }
        return;
    }

    /* Fallback: basic lower/upper memory information (KiB counters). */
    u32 mem_lower = *(volatile u32 *)(mbi + 4);
    u32 mem_upper = *(volatile u32 *)(mbi + 8);
    record_region(0, (u64)mem_lower * 1024, 1);
    record_region(KERNEL_LMA, (u64)mem_upper * 1024, 1);
}

/* ---------------------------------------------------------------------------
 * Initialization
 * ------------------------------------------------------------------------- */

static void mark_range_available(u64 start, u64 end) {
    if (start >= BASE_PHYS_LIMIT) return;
    if (end > BASE_PHYS_LIMIT) end = BASE_PHYS_LIMIT;
    u32 pfn0 = (u32)(start / PAGE_SIZE);
    u32 pfn1 = (u32)(end / PAGE_SIZE);
    if (pfn0 > highest_pfn) highest_pfn = pfn0;
    if (pfn1 > highest_pfn) highest_pfn = pfn1;
    u32 pfn;
    for (pfn = pfn0; pfn < pfn1; pfn++) {
        frame_state[pfn] = ST_AVAIL;
    }
}

static void mark_range_reserved(u64 start, u64 end) {
    if (start >= BASE_PHYS_LIMIT) return;
    if (end > BASE_PHYS_LIMIT) end = BASE_PHYS_LIMIT;
    u32 pfn0 = (u32)(start / PAGE_SIZE);
    u32 pfn1 = (u32)(end / PAGE_SIZE);
    u32 pfn;
    for (pfn = pfn0; pfn < pfn1; pfn++) {
        frame_state[pfn] = ST_RESERVED;
    }
}

/* Hand every AVAIL run in [lo_pfn, hi_pfn) to the buddy allocator. */
static void buddy_consume(u32 lo_pfn, u32 hi_pfn) {
    u32 pfn = lo_pfn;
    while (pfn < hi_pfn) {
        if (frame_state[pfn] != ST_AVAIL) {
            pfn++;
            continue;
        }
        u32 start = pfn;
        while (pfn < hi_pfn && frame_state[pfn] == ST_AVAIL) {
            pfn++;
        }
        add_run(start, pfn);
    }
}

void pmm_init(u64 mbi_paddr) {
    u32 i;
    u32 n;

    managed_total = 0;
    free_count = 0;
    highest_pfn = 0;
    region_count = 0;
    hp_count = 0;
    numa_node_cnt = 1;

    for (i = 0; i < MAX_SECTIONS; i++) {
        sec_state[i] = 0;
        sec_node[i] = 0;
        sec_meta_phys[i] = 0;
    }
    bind_base_sections_if_needed();

    for (n = 0; n < MAX_NUMA_NODES; n++) {
        node_managed[n] = 0;
        node_free[n] = 0;
        node_base_pa[n] = 0;
        node_end_pa[n] = 0;
        node_online[n] = (u8)(n == 0 ? 1 : 0);
        for (i = 0; i <= MAX_ORDER; i++) {
            node_free_head[n][i] = NIL;
        }
    }
    sync_node0_heads();
    for (i = 0; i < MAX_FRAMES; i++) {
        frame_state[i] = ST_RESERVED;
        frame_node_base[i] = 0;
    }

    parse_mb1(mbi_paddr);

    /* Pass 1: every type-1 (available RAM) region inside [0, 4 GiB) becomes
     * AVAIL; RAM above 4 GiB is brought online below via sparse hotplug. */
    for (i = 0; i < region_count; i++) {
        if (region_type[i] == 1) {
            mark_range_available(region_base[i],
                                 region_base[i] + region_len[i]);
        }
    }

    /* Pass 2: carve out BIOS/low-1MiB and the kernel image. */
    u64 kernel_phys_end = (u64)(&_kernel_end) - KERNEL_VMA;
    kernel_phys_end = (kernel_phys_end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    mark_range_reserved(0, KERNEL_LMA);
    mark_range_reserved(KERNEL_LMA, kernel_phys_end);

    /* Pass 3a: build the buddy allocator over the statically-mapped first
     * gigabyte so page-table frames can be allocated immediately. */
    u32 window_pfn = (u32)(BOOT_WINDOW / PAGE_SIZE);   /* 262144 */
    if (highest_pfn < window_pfn) window_pfn = highest_pfn;
    buddy_consume(0, window_pfn);

    /* Pass 3b: extend HHDM and consume RAM in [1 GiB, 4 GiB). */
    if (highest_pfn > (u32)(BOOT_WINDOW / PAGE_SIZE)) {
        u64 root = vmm_kernel_root();
        for (i = 0; i < region_count; i++) {
            if (region_type[i] != 1) continue;
            u64 base = region_base[i];
            u64 end = base + region_len[i];
            if (end <= BOOT_WINDOW) continue;
            if (base < BOOT_WINDOW) base = BOOT_WINDOW;
            if (end > BASE_PHYS_LIMIT) end = BASE_PHYS_LIMIT;
            if (base < end) {
                vmm_hhdm_extend(root, base, end);
            }
        }
        buddy_consume((u32)(BOOT_WINDOW / PAGE_SIZE), highest_pfn);
    }

    /* Pass 3c: dynamically online any RAM above 4 GiB using sparse section
     * metadata allocated from the already-online lower buddy. */
    for (i = 0; i < region_count; i++) {
        if (region_type[i] != 1) continue;
        u64 base = region_base[i];
        u64 end = base + region_len[i];
        if (end <= BASE_PHYS_LIMIT) continue;
        if (base < BASE_PHYS_LIMIT) base = BASE_PHYS_LIMIT;
        if (end > MAX_PHYS) end = MAX_PHYS;
        if (base < end) {
            (void)pmm_hotplug_add(base, end - base, 0);
        }
    }

    /* Tear down the temporary identity mapping. */
    u64 pml4_phys = (u64)(&boot_pml4[0]);
    *phys32(pml4_phys) = 0;
    tlb_flush();
}

/* ---------------------------------------------------------------------------
 * Diagnostics / statistics
 * ------------------------------------------------------------------------- */

u32 pmm_region_count(void) {
    return region_count;
}

u64 pmm_region_base(u32 i) {
    if (i >= region_count) return 0;
    return region_base[i];
}

u64 pmm_region_len(u32 i) {
    if (i >= region_count) return 0;
    return region_len[i];
}

u32 pmm_region_type(u32 i) {
    if (i >= region_count) return 0;
    return region_type[i];
}

u64 pmm_total_pages(void) {
    return managed_total;
}

u64 pmm_free_pages_count(void) {
    return free_count;
}

u64 pmm_used_pages(void) {
    return managed_total - free_count;
}

u32 pmm_max_order(void) {
    return MAX_ORDER;
}
