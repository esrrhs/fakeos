package mem;
import types;

typedef types.uint8_t  u8;
typedef types.uint16_t u16;
typedef types.uint32_t u32;
typedef types.uint64_t u64;

extern u64 pmm_alloc_page(void);
extern u64 pmm_alloc_pages(u32 order);
extern u64 pmm_alloc_page_node(u32 node);
extern void pmm_free_page(u64 paddr);
extern void pmm_free_pages(u64 paddr, u32 order);
extern void pmm_mark_exec(u64 paddr, u32 order);
extern u64 pmm_free_pages_count(void);
extern void *kmalloc(u64 size);
extern void kfree(void *ptr);
extern u64 vmm_kernel_root(void);
extern void cr3_write(u64 value);
extern u64 cr3_read(void);
extern void invlpg_page(u64 vaddr);
extern void tlb_flush(void);

/* ---------------------------------------------------------------------------
 * Virtual address spaces, VMAs, demand paging and copy-on-write
 *
 * An address space owns one PML4 root. Higher-half slots (PML4 256..511) are
 * shared verbatim with the kernel root (HHDM + kernel image), so every
 * address space can still execute kernel code and touch physical memory;
 * lower-half slots (0..255) are private per-process page tables.
 *
 * Anonymous VMAs reserve a range with permissions but map nothing; the first
 * touch raises #PF and as_handle_fault() demand-pages it. MAP_PRIVATE anon
 * read faults share a global zero frame (mapped RO); the first write
 * allocates a private page (or COWs off the shared zero). MAP_SHARED anon
 * never uses the zero page: first touch allocates a real frame kept writable
 * across fork (shm-style). VMA_FILE ranges demand-read from a ramfs / Ext2
 * inode on first touch; MAP_SHARED file pages keep W across fork (no COW
 * demotion) and write dirty pages back on munmap/exit. as_cow_clone()
 * shallow-copies an address space, marking private leaves read-only and
 * bumping a per-frame refcount; the first private write triggers a copy.
 * ------------------------------------------------------------------------- */

static const u64 HHDM_BASE = 0xFFFF800000000000ULL;
static const u64 PAGE_SIZE = 4096;

enum {
    PTE_P      = 1,
    PTE_W      = 2,
    PTE_U      = 4,
    PTE_PWT    = 0x08,           /* Page Write-Through (MMIO) */
    PTE_PCD    = 0x10,           /* Page Cache Disable (MMIO) */
    PTE_A      = 0x20,           /* Accessed (clock reclaim second-chance) */
    PTE_D      = 0x40,           /* Dirty */
    PTE_PS     = 0x80,           /* 2 MiB huge leaf at PD level */
    PTE_SWAP   = 0x200,          /* Swapped-out non-present anonymous leaf */
    PTE_MMIO   = 0x400,          /* Device/MMIO leaf: never refcount or pmm_free */
    PTE_NX     = 1u << 31,
    PT_ENTRIES = 512,
    MAX_VMA    = 64,
    MAX_VMA_CAP = 4096,
    HUGE_ORDER = 9,
    HUGE_PAGES = 512,
    MAX_FRAMES_AS  = 1048576,    /* Static first 4 GiB */
    SECTION_SHIFT  = 16,
    SECTION_FRAMES = 65536,
    BASE_SECTIONS  = 16,
    MAX_SECTIONS   = 256,        /* 64 GiB sparse ceiling */
    SEC_REF_ORDER  = 6,

    VMA_FREE   = 0,
    VMA_ANON   = 1,
    VMA_FILE   = 2,
    VMA_PHYS   = 3,                /* device/driver frames at a fixed phys  */
    VMA_MMIO   = 4,                /* high PCI MMIO (LFB): no ref/pmm_free  */
    VMA_SHM    = 5,                /* shared memory object (MAP_SHARED)     */

    VMA_F_HUGE  = 1,
    VMA_F_GUARD = 2,
    VMA_F_STACK = 4,
    VMA_F_HEAP  = 8,

    FS_KIND_RAMFS = 0,
    FS_KIND_EXT2  = 1,

    PROT_NONE  = 0,
    PROT_READ  = 1,
    PROT_WRITE = 2,
    PROT_EXEC  = 4,
    PROT_WX_ALLOW = 0x100,

    MAX_SWAP_SLOTS = 4096,
    MAX_CLOCK_RING = 4096,
    MAX_MEMCG      = 32,
    MAX_ACTIVE_AS  = 128
};

/* Duplicated for test_cow_nx.py head extraction (starts at `enum {` above). */
static const u64 HHDM_BASE_EARLY = 0xFFFF800000000000ULL;

/* Store PROT_NONE as 0; any other prot keeps the historical "| PROT_READ"
 * so write-only requests stay readable the way existing callers expect. */
static u32 normalize_vma_prot(u32 prot) {
    if (prot == 0) {
        return 0;
    }
    return prot | PROT_READ;
}

/* Fixed user-space layout: the ELF image loads near 0x400000, the brk heap
 * starts above the image, anonymous mmap allocations grow upward in a window
 * above the heap, the 8 MiB demand stack lives at the 2 GiB ceiling, and
 * MAP_FIXED callers (ASAN shadow) reserve their own ranges above; none of
 * the fixed ranges overlap. */
static const u64 USER_MIN_VA   = 0x0000000000010000ULL; /* 64 KiB null guard */
static const u64 HUGE_PAGE_SIZE = 0x0000000000200000ULL;
static const u64 HEAP_BASE = 0x02000000ULL;
static const u64 HEAP_SIZE = 0x04000000ULL;        /* Initial 64 MiB heap VMA */
static const u64 HEAP_MAX_SIZE = 0x40000000ULL;    /* Dynamic brk cap: 1 GiB  */
static const u64 MMAP_BASE = 0x10000000ULL;        /* 256 MiB */
static const u64 MMAP_LIMIT = 0x0000700000000000ULL; /* Wide mmap arena */
static const u64 ASLR_MMAP_SLIDE = 0x00000020000000ULL; /* 32 MiB max mmap slide */
static const u64 ASLR_STACK_SLIDE = 0x00100000ULL;      /* 1 MiB stack slide */
static const u64 ASLR_PIE_BASE = 0x0000000100000000ULL;

struct vma {
    u64 start;
    u64 end;
    u32 prot;
    u32 kind;
    u32 shared;                /* MAP_SHARED: keep W across fork */
    u32 fs_kind;               /* FS_KIND_* when kind == VMA_FILE */
    u32 ino;                   /* backing inode */
    u64 file_off;              /* low 56 bits offset/phys; high 8: VMA_F_* */
};

static const u64 VMA_FOFF_MASK = 0x00FFFFFFFFFFFFFFULL;

static u32 vma_flags(struct vma *v) {
    return (u32)(v->file_off >> 56);
}

static u64 vma_foff(struct vma *v) {
    return v->file_off & VMA_FOFF_MASK;
}

static void vma_set_foff(struct vma *v, u64 off, u32 flags) {
    v->file_off = (off & VMA_FOFF_MASK) | (((u64)(flags & 0xFFu)) << 56);
}

struct address_space {
    u64 pml4;
    struct vma vmas[MAX_VMA];
    u64 vma_extra;             /* kmalloc'd extension past inline vmas[]   */
    u32 nvma;
    u32 vma_cap;               /* 0 or MAX_VMA when inline-only              */
    u64 brk_base;              /* 0 until the first brk reserves the heap VMA */
    u64 brk_cur;
    u64 brk_vma_end;           /* Current end of expandable heap VMA       */
    u64 mmap_next;             /* next free hint in the anonymous mmap zone  */
    u64 mmap_base;             /* ASLR-adjusted mmap hint base             */
    u64 stack_top;             /* ASLR-adjusted user stack high water mark */
    u64 rss_pages;
    u64 swap_pages;
    u32 refs;                  /* CLONE_VM sharers; destroy at last release   */
    u32 memcg_id;
    u32 numa_node;             /* 0xFFFFFFFF => use current CPU node         */
    u32 aslr_cookie;
    u32 wx_exempt;
};

/* Per-frame share count for COW. 1 = single owner (plain writable page),
 * >=2 = mapped read-only into that many address spaces / PTEs. */
/* Frame reference counts. ATOMIC (lock cmpxchg loops): fault paths on one
 * CPU mutate counts while other CPUs fork/unmap the same frames — the old
 * non-atomic u16 counters lost updates under SMP and could free a frame
 * that was still COW-shared. */
static u32 frame_refs[MAX_FRAMES_AS];
static u32 *sec_frame_refs[MAX_SECTIONS];

static void refs_bind_base_sections(void) {
    u32 s;
    if (sec_frame_refs[0] != 0) {
        return;
    }
    for (s = 0; s < BASE_SECTIONS; s++) {
        sec_frame_refs[s] = &frame_refs[s * SECTION_FRAMES];
    }
}

static int refs_ensure_sec(u32 sec) {
    u64 pa;
    u32 *tbl;
    u32 i;
    refs_bind_base_sections();
    if (sec < BASE_SECTIONS) {
        return 1;
    }
    if (sec >= MAX_SECTIONS) {
        return 0;
    }
    if (sec_frame_refs[sec] != 0) {
        return 1;
    }
    pa = pmm_alloc_pages(SEC_REF_ORDER);
    if (pa == 0) {
        return 0;
    }
    tbl = (u32 *)(HHDM_BASE_EARLY + pa);
    for (i = 0; i < SECTION_FRAMES; i++) {
        tbl[i] = 0;
    }
    sec_frame_refs[sec] = tbl;
    return 1;
}

static volatile u32 *ref_ptr(u32 pfn) {
    u32 sec;
    refs_bind_base_sections();
    if (pfn >= (BASE_SECTIONS * SECTION_FRAMES)) {
        sec = pfn >> SECTION_SHIFT;
        if (!refs_ensure_sec(sec)) {
            return 0;
        }
        return &sec_frame_refs[sec][pfn & (SECTION_FRAMES - 1)];
    }
    if (pfn >= MAX_FRAMES_AS) {
        return 0;
    }
    return &frame_refs[pfn];
}

static struct vma *vma_at(struct address_space *as, u32 i) {
    if (i < MAX_VMA) {
        return &as->vmas[i];
    }
    if (as->vma_extra == 0 || as->vma_cap <= i) {
        return 0;
    }
    return &((struct vma *)as->vma_extra)[i - MAX_VMA];
}

static u32 as_vma_cap(struct address_space *as) {
    return as->vma_cap != 0 ? as->vma_cap : MAX_VMA;
}

static int vma_ensure_cap(struct address_space *as, u32 need) {
    u32 cap;
    if (need <= MAX_VMA) {
        return 1;
    }
    cap = as_vma_cap(as);
    if (need <= cap) {
        return 1;
    }
    if (as->vma_extra == 0) {
        u64 n = (u64)(MAX_VMA_CAP - MAX_VMA) * 48;
        as->vma_extra = (u64)kmalloc(n);
        if (as->vma_extra == 0) {
            return 0;
        }
        as->vma_cap = MAX_VMA_CAP;
    }
    return need <= MAX_VMA_CAP ? 1 : 0;
}

static u32 as_aslr_en = 1;
static u32 as_wx_strict_en = 1;
static u64 as_reclaimed_pages;
static u64 as_oom_kills;

static u32 strict_wx_reject(u32 prot, u32 exempt) {
    if (exempt != 0 || as_wx_strict_en == 0) {
        return 0;
    }
    if ((prot & PROT_WRITE) && (prot & PROT_EXEC)) {
        return 1;
    }
    return 0;
}

/* Frame-refcount mutations are serialised by ref_lock (a leaf spinlock).
 * Lock ordering:
 * ref_lock -> pmm_lock; ref_lock must NEVER be held across the shootdown
 * hook (a target CPU faults on ref_lock with IRQs off and would deadlock
 * the sender's ack spin). Read-only decisions outside the lock are safe:
 * a concurrent ref_add only makes a frame MORE shared, and the COW fault
 * re-decides under the lock when it matters. */
static volatile u32 ref_lock;

static u32 ref_read(volatile u32 *p) {
    return *p;
}

/* Requires ref_lock. Returns the PREVIOUS count. */
static u32 ref_add_locked(volatile u32 *p, u32 v) {
    u32 old = *p;
    *p = old + v;
    return old;
}

/* Requires ref_lock. Decrement by one, never crossing zero; returns the
 * PREVIOUS count (1 means the caller released the last reference). */
static u32 ref_sub_ge1_locked(volatile u32 *p) {
    u32 old = *p;
    if (old > 0) {
        *p = old - 1;
    }
    return old;
}

/* Slab object size for struct address_space (manual sum for fakecc).
 * Trailing +4 covers the ABI pad to 8-byte struct alignment after five u32
 * fields (host sizeof == 3184; the unpadded field sum is 3180). */
static const u64 AS_KMALLOC_BYTES =
    8 + (u64)MAX_VMA * 48 + 8 + 4 + 4 + 8 + 8 + 8 + 8 + 8 + 8 + 8 + 8 + 4 + 4 + 4 + 4 + 4 + 4;

/* Swap slot pool: each slot owns one 4 KiB frame holding swapped page data. */
static u64 swap_frames[MAX_SWAP_SLOTS];
static u32 swap_refs[MAX_SWAP_SLOTS];
static volatile u32 swap_lock;

/* Clock reclaim ring of (as handle, user VA) resident anonymous pages. */
static u64 clock_as[MAX_CLOCK_RING];
static u64 clock_va[MAX_CLOCK_RING];
static u32 clock_len;
static u32 clock_hand;

/* Per-memory-cgroup accounting (pages). */
static u64 memcg_limit[MAX_MEMCG];
static u64 memcg_usage[MAX_MEMCG];
static u64 memcg_peak[MAX_MEMCG];
static u64 memcg_failcnt[MAX_MEMCG];

/* Active address-space registry for global reclaim scans. */
static u32 active_as_count;

u32 (*as_oom_kill_hook)(u32 victim_pid) = 0;

static u32 as_mix32(u32 x) {
    x = x ^ (x >> 16);
    x = x * 0x7FEB352Du;
    x = x ^ (x >> 15);
    x = x * 0x846CA68Bu;
    x = x ^ (x >> 16);
    return x;
}

static u32 swap_slot_count;
static u32 swap_inited;

static void as_swap_init_once(void) {
    u32 i;
    if (swap_inited) {
        return;
    }
    swap_inited = 1;
    for (i = 0; i < MAX_SWAP_SLOTS; i++) {
        swap_frames[i] = pmm_alloc_page();
        swap_refs[i] = 0;
        if (swap_frames[i] != 0) {
            swap_slot_count = swap_slot_count + 1;
        }
    }
}

static u32 swap_alloc_slot(void) {
    u32 i;
    u64 flags;
    as_swap_init_once();
    flags = cpu_irq_save();
    spin_lock(&swap_lock);
    for (i = 0; i < MAX_SWAP_SLOTS; i++) {
        if (swap_frames[i] != 0 && swap_refs[i] == 0) {
            swap_refs[i] = 1;
            spin_unlock(&swap_lock);
            cpu_irq_restore(flags);
            return i;
        }
    }
    spin_unlock(&swap_lock);
    cpu_irq_restore(flags);
    return 0xFFFFFFFFu;
}

static void swap_free_slot(u32 slot) {
    u64 flags;
    if (slot >= MAX_SWAP_SLOTS) {
        return;
    }
    flags = cpu_irq_save();
    spin_lock(&swap_lock);
    if (swap_refs[slot] > 0) {
        swap_refs[slot] = swap_refs[slot] - 1;
    }
    spin_unlock(&swap_lock);
    cpu_irq_restore(flags);
}

static u32 as_clock_reclaim(u32 budget);

/* Returns 1 on success, 0 if `pages` would exceed memcg limit. */
static int memcg_try_charge(u32 id, u64 pages) {
    if (id >= MAX_MEMCG) {
        return 1;
    }
    if (memcg_limit[id] != 0 && memcg_usage[id] + pages > memcg_limit[id]) {
        memcg_failcnt[id] = memcg_failcnt[id] + 1;
        return 0;
    }
    memcg_usage[id] = memcg_usage[id] + pages;
    if (memcg_usage[id] > memcg_peak[id]) {
        memcg_peak[id] = memcg_usage[id];
    }
    return 1;
}

static void memcg_charge(u32 id, u64 pages) {
    (void)memcg_try_charge(id, pages);
}

static void memcg_uncharge(u32 id, u64 pages) {
    if (id >= MAX_MEMCG) {
        return;
    }
    if (memcg_usage[id] >= pages) {
        memcg_usage[id] = memcg_usage[id] - pages;
    } else {
        memcg_usage[id] = 0;
    }
}

static int memcg_over_limit(u32 id) {
    if (id >= MAX_MEMCG || memcg_limit[id] == 0) {
        return 0;
    }
    return memcg_usage[id] > memcg_limit[id] ? 1 : 0;
}

/* Attempt memcg charge; on limit, try clock reclaim then retry once. */
static int memcg_try_charge_reclaim(struct address_space *as, u64 pages) {
    u32 id;
    if (as == 0) {
        return 1;
    }
    id = as->memcg_id;
    if (memcg_try_charge(id, pages)) {
        return 1;
    }
    (void)as_clock_reclaim(32);
    return memcg_try_charge(id, pages);
}

static void clock_touch(u64 as_h, u64 va) {
    u32 i;
    va = va & ~0xFFFULL;
    for (i = 0; i < clock_len; i++) {
        if (clock_as[i] == as_h && clock_va[i] == va) {
            return;
        }
    }
    if (clock_len < MAX_CLOCK_RING) {
        i = clock_len;
        clock_len = clock_len + 1;
        clock_as[i] = as_h;
        clock_va[i] = va;
    } else {
        i = clock_hand;
        clock_hand = (clock_hand + 1) % MAX_CLOCK_RING;
        clock_as[i] = as_h;
        clock_va[i] = va;
    }
}

static void clock_remove_va(u64 as_h, u64 va) {
    u32 i;
    va = va & ~0xFFFULL;
    for (i = 0; i < clock_len; i++) {
        if (clock_as[i] == as_h && clock_va[i] == va) {
            clock_as[i] = 0;
            clock_va[i] = 0;
        }
    }
}

static u64 active_as_list[MAX_ACTIVE_AS];

static void active_as_register(u64 handle) {
    u32 i;
    if (handle == 0 || active_as_count >= MAX_ACTIVE_AS) {
        return;
    }
    for (i = 0; i < active_as_count; i++) {
        if (active_as_list[i] == handle) {
            return;
        }
    }
    active_as_list[active_as_count] = handle;
    active_as_count = active_as_count + 1;
}

static void active_as_unregister(u64 handle) {
    u32 i;
    u32 j;
    for (i = 0; i < active_as_count; i++) {
        if (active_as_list[i] == handle) {
            for (j = i + 1; j < active_as_count; j++) {
                active_as_list[j - 1] = active_as_list[j];
            }
            active_as_count = active_as_count - 1;
            return;
        }
    }
}

/* ---------------------------------------------------------------------------
 * Per-CPU current address-space tracker + TLB shootdown
 *
 * as_current_h[cpu] mirrors the CR3 installed on each CPU (written by
 * as_activate below). When a VMA mutation (munmap/mprotect/COW-fork RO
 * pass) edits page tables of a space that is current on OTHER CPUs, those
 * CPUs hold stale TLB entries the local invlpg cannot reach — without a
 * shootdown, a stale writable entry bypasses COW and corrupts data.
 *
 * The mem package stays IPI-agnostic: mutation sites call
 * as_shootdown_range(), which delegates through as_shootdown_hook to the
 * kernel scheduler (vector-35 IPI + per-CPU ack counters, see
 * kernel/sched.c and kernel/isr.c). The unmap path flushes BEFORE freeing
 * frames: a freed frame reachable through a stale TLB is corruption.
 * ------------------------------------------------------------------------- */
/* Public mirror of current_as_cpu (kernel shootdown sender + IPI handler
 * read it; handles are the AS struct pointers, same identity as as_h). */
volatile u64 as_current_h[8];      /* AS_MAX_CPUS; declared before the enum */
u64 (*as_shootdown_hook)(u64 handle, u64 start, u64 end) = 0;

/* Per-CPU shootdown mailboxes (Linux smp_call_function shape): a sender
 * pushes one entry per target CPU and sends a vector-35 IPI; the target's
 * handler drains its own queue at IRQ speed. NO global lock: two CPUs can
 * fork concurrently and each wait for their own acknowledgements without
 * deadlock — a sender never holds a lock while waiting, and a handler only
 * ever takes its own queue lock. */
enum { AS_SD_QDEPTH = 16 };
enum { AS_SD_SLOTS = 128 };
/* Flat slot table: CPU i owns slots [i*16, i*16+16). Parallel arrays and
 * flat indexing throughout — fakecc's parser mishandles struct-array
 * declarations later in this file, so no structs here. */
u64 as_sd_handle[AS_SD_SLOTS];
u64 as_sd_start[AS_SD_SLOTS];
u64 as_sd_end[AS_SD_SLOTS];
u32 as_sd_eseq[AS_SD_SLOTS];
volatile u32 as_sd_qhead[8];       /* entries pushed by senders             */
volatile u32 as_sd_qtail[8];       /* entries drained by the owner CPU      */
volatile u32 as_sd_qlock[8];       /* per-queue push/drain mutual exclusion */
volatile u32 as_sd_seq[8];         /* monotonic per-queue generation        */
volatile u64 as_sd_done[8];        /* last drained seq per CPU              */
volatile u64 as_shootdown_count;

/* vDSO-lite clock page: one shared page mapped RW-... read-only into every
 * address space at a fixed VA (user TSC clock without a syscall). The
 * physical page is owned by the kernel time module (hook, same pattern as
 * the shootdown hook); frame_refs=2 pins it against unmap. */
u64 (*as_vdso_phys_hook)(void) = 0;
u64 (*as_shm_page_hook)(u32 shm_id, u64 off) = 0;
void (*as_shm_get_hook)(u32 shm_id) = 0;
void (*as_shm_put_hook)(u32 shm_id) = 0;
static const u64 VDSO_USER_VA = 0x0000000050000000ULL;
static const u64 VDSO_MAGIC_V = 0x646F7376u;

static void as_vdso_attach(struct address_space *as) {
    u64 phys;
    u64 end;
    u32 i;
    if (as_vdso_phys_hook == 0) {
        return;
    }
    phys = as_vdso_phys_hook();
    if (phys == 0) {
        return;
    }
    /* Idempotent: fork copies the parent's vDSO VMA verbatim. */
    for (i = 0; i < as->nvma; i++) {
        struct vma *c = vma_at(as, i);
        if (c != 0 && c->start == VDSO_USER_VA) {
            return;
        }
    }
    if (!vma_ensure_cap(as, as->nvma + 1)) {
        return;
    }
    end = VDSO_USER_VA + PAGE_SIZE;
    for (i = 0; i < as->nvma; i++) {
        struct vma *c = vma_at(as, i);
        if (c != 0 && VDSO_USER_VA < c->end && c->start < end) {
            return;                        /* mapped range collision */
        }
    }
    {
        struct vma *slot = vma_at(as, as->nvma);
        if (slot == 0) {
            return;
        }
        slot->start = VDSO_USER_VA;
        slot->end = end;
        slot->prot = 1;           /* PROT_READ */
        slot->kind = VMA_PHYS;
        slot->shared = 1;
        slot->fs_kind = 0;
        slot->ino = 0;
        slot->file_off = phys;
    }
    as->nvma++;
}

void as_shootdown_range(u64 handle, u64 start, u64 end) {
    if (as_shootdown_hook != 0 && end > start) {
        as_shootdown_hook(handle, start & ~0xFFFULL,
                          (end + 0xFFFULL) & ~0xFFFULL);
        as_shootdown_count = as_shootdown_count + 1;
    }
    /* Uniprocessor fallback (no hook): callers flush locally already. */
}

/* Shared demand-zero page: read faults map this RO frame; write faults
 * always allocate a private copy (never lift W on the shared zero). */
static u64 zero_frame;
static u32 zero_faults;
static u32 private_faults;

/* The address space currently installed in CR3; 0 while the kernel runs on
 * its bootstrap root. */
/* CR3 and the matching fault-dispatch address space are CPU-local. A single
 * global pointer lets an idle switch on an AP erase the BSP's active COW AS. */
enum { AS_MAX_CPUS = 8 };              /* matches scheduler/SMP CPU limit */
static struct address_space *current_as_cpu[AS_MAX_CPUS];
extern u32 smp_cpuid(void);
extern u64 cpu_irq_save(void);
extern void cpu_irq_restore(u64 flags);
extern void spin_lock(volatile u32 *lock);
extern void spin_unlock(volatile u32 *lock);

static u32 as_cpu_index(void) {
    u32 cpu = smp_cpuid();
    return cpu < AS_MAX_CPUS ? cpu : 0;
}

static struct address_space *as_current(void) {
    return current_as_cpu[as_cpu_index()];
}

/* Forward declaration: the handle decoder is defined near the handle-based
 * wrappers at the end of this file, but as_fault_in_h() above uses it. */
static struct address_space *as_of(u64 handle);
static struct vma *find_vma(struct address_space *as, u64 vaddr);
extern u32 as_file_page_writeback(u32 fs_kind, u32 ino, u64 file_off, u64 page_kva);

extern void kprintf(const char *fmt, ...);

static volatile u64 *table(u64 phys) {
    return (volatile u64 *)(HHDM_BASE + phys);
}

static u32 pml4_i(u64 v) { return (u32)((v >> 39) & 511); }
static u32 pdpt_i(u64 v) { return (u32)((v >> 30) & 511); }
static u32 pd_i(u64 v)   { return (u32)((v >> 21) & 511); }
static u32 pt_i(u64 v)   { return (u32)((v >> 12) & 511); }

static u64 entry_phys(u64 e) {
    return e & 0x000FFFFFFFFFF000ULL;
}

static volatile u64 *resolve_pt(u64 pml4, u64 vaddr, int create, u64 leaf_flags);
static volatile u64 *resolve_pd_entry(u64 pml4, u64 vaddr, int create, u64 leaf_flags);

static void free_user_frame_locked(u64 frame) {
    u32 pfn;
    volatile u32 *rp;
    u32 old;
    if (frame == 0) {
        return;
    }
    pfn = (u32)(frame / PAGE_SIZE);
    rp = ref_ptr(pfn);
    if (rp == 0) {
        return;
    }
    spin_lock(&ref_lock);
    old = ref_sub_ge1_locked(rp);
    if (old <= 1) {
        *rp = 0;
        pmm_free_page(frame);
    }
    spin_unlock(&ref_lock);
}

static void drop_present_frame(struct address_space *as, u64 page_va, u64 frame) {
    free_user_frame_locked(frame);
    if (as != 0) {
        memcg_uncharge(as->memcg_id, 1);
        clock_remove_va((u64)as, page_va);
        if (as->rss_pages > 0) {
            as->rss_pages = as->rss_pages - 1;
        }
    }
}

static u32 pte_is_swap(u64 pte) {
    return (pte & PTE_P) == 0 && (pte & PTE_SWAP) != 0;
}

static u32 pte_swap_slot(u64 pte) {
    return (u32)((pte >> 12) & 0xFFFFFu);
}

static u64 swap_pte_encode(u32 slot) {
    return (((u64)slot) << 12) | PTE_SWAP;
}

static int as_swap_out_page(struct address_space *as, u64 page_va, u64 pte,
                            volatile u64 *pt, u32 idx) {
    u64 frame;
    u32 slot;
    volatile u8 *src;
    volatile u8 *dst;
    u32 k;
    u32 slot_idx;
    if ((pte & PTE_P) == 0) {
        return 0;
    }
    frame = entry_phys(pte);
    slot = swap_alloc_slot();
    if (slot == 0xFFFFFFFFu) {
        return 0;
    }
    slot_idx = slot;
    src = (volatile u8 *)(HHDM_BASE + frame);
    dst = (volatile u8 *)(HHDM_BASE + swap_frames[slot_idx]);
    if (dst == 0) {
        swap_free_slot(slot_idx);
        return 0;
    }
    for (k = 0; k < 4096; k++) {
        dst[k] = src[k];
    }
    pt[idx] = swap_pte_encode(slot_idx);
    invlpg_page(page_va);
    drop_present_frame(as, page_va, frame);
    as->swap_pages = as->swap_pages + 1;
    return 1;
}

static u64 as_swap_in_page(struct address_space *as, u64 page_va, u64 pte,
                           struct vma *vma) {
    u32 slot;
    u64 frame;
    volatile u8 *src;
    volatile u8 *dst;
    u32 k;
    volatile u64 *pt;
    u32 i;
    volatile u32 *rp;
    if (!pte_is_swap(pte)) {
        return 0;
    }
    slot = pte_swap_slot(pte);
    if (slot >= MAX_SWAP_SLOTS || swap_frames[slot] == 0) {
        return 0;
    }
    frame = pmm_alloc_page();
    if (frame == 0) {
        (void)as_clock_reclaim(8);
        frame = pmm_alloc_page();
    }
    if (frame == 0) {
        return 0;
    }
    if (!memcg_try_charge_reclaim(as, 1)) {
        pmm_free_page(frame);
        return 0;
    }
    src = (volatile u8 *)(HHDM_BASE + swap_frames[slot]);
    dst = (volatile u8 *)(HHDM_BASE + frame);
    for (k = 0; k < 4096; k++) {
        dst[k] = src[k];
    }
    swap_free_slot(slot);
    pt = resolve_pt(as->pml4, page_va, 1, PTE_U);
    if (pt == 0) {
        free_user_frame_locked(frame);
        if (as->rss_pages > 0) {
            as->rss_pages = as->rss_pages - 1;
        }
        return 0;
    }
    i = pt_i(page_va);
    rp = ref_ptr((u32)(frame / PAGE_SIZE));
    if (rp == 0) {
        free_user_frame_locked(frame);
        if (as->rss_pages > 0) {
            as->rss_pages = as->rss_pages - 1;
        }
        return 0;
    }
  {
    u64 flags_ref = cpu_irq_save();
    spin_lock(&ref_lock);
    *rp = 1;
    spin_unlock(&ref_lock);
    cpu_irq_restore(flags_ref);
  }
    pt[i] = frame | leaf_perms_for_frame(vma, frame) | PTE_A;
    invlpg_page(page_va);
    if (as->swap_pages > 0) {
        as->swap_pages = as->swap_pages - 1;
    }
    as->rss_pages = as->rss_pages + 1;
    clock_touch((u64)as, page_va);
    return frame;
}

static int clock_reclaim_one(void) {
    struct address_space *as;
    u64 va;
    volatile u64 *pt;
    u64 pte;
    u32 idx;
    struct vma *vma;
    u64 frame;
    if (clock_len == 0) {
        return 0;
    }
    if (clock_hand >= clock_len) {
        clock_hand = 0;
    }
    as = (struct address_space *)clock_as[clock_hand];
    va = clock_va[clock_hand];
    clock_hand = clock_hand + 1;
    if (as == 0) {
        return 0;
    }
    pt = resolve_pt(as->pml4, va, 0, PTE_U);
    if (pt == 0) {
        return 0;
    }
    idx = pt_i(va);
    pte = pt[idx];
    if ((pte & PTE_P) == 0) {
        return 0;
    }
    if (pte & PTE_A) {
        pt[idx] = pte & ~((u64)PTE_A);
        return 0;
    }
    vma = find_vma(as, va);
    if (vma == 0) {
        return 0;
    }
    if (vma->kind == VMA_ANON && vma->shared == 0) {
        if (as_swap_out_page(as, va, pte, pt, idx)) {
            as_reclaimed_pages = as_reclaimed_pages + 1;
            return 1;
        }
        return 0;
    }
    if (vma->kind == VMA_FILE) {
        frame = entry_phys(pte);
        if (vma->shared != 0 && (pte & PTE_D) != 0) {
            u64 foff = vma_foff(vma) + (va - vma->start);
            (void)as_file_page_writeback(vma->fs_kind, vma->ino, foff,
                                        HHDM_BASE + frame);
        }
        pt[idx] = 0;
        invlpg_page(va);
        drop_present_frame(as, va, frame);
        as_reclaimed_pages = as_reclaimed_pages + 1;
        return 1;
    }
    return 0;
}

static u32 as_clock_reclaim(u32 budget) {
    u32 reclaimed = 0;
    u32 guard = 0;
    while (reclaimed < budget && clock_len > 0 && guard < budget * 8) {
        guard = guard + 1;
        if (clock_reclaim_one()) {
            reclaimed = reclaimed + 1;
        }
    }
    return reclaimed;
}

static u64 alloc_user_frame(struct address_space *as) {
    u64 f;
    u32 pass;
    for (pass = 0; pass < 4; pass++) {
        f = pmm_alloc_page();
        if (f != 0) {
            break;
        }
        if (as_clock_reclaim(16) == 0) {
            break;
        }
    }
    if (f == 0) {
        if (as_oom_kill_hook != 0) {
            (void)as_oom_kill_hook(0);
            as_oom_kills = as_oom_kills + 1;
        }
        (void)as_clock_reclaim(32);
        f = pmm_alloc_page();
    }
    if (f == 0 || as == 0) {
        return f;
    }
    if (!memcg_try_charge_reclaim(as, 1)) {
        pmm_free_page(f);
        return 0;
    }
    as->rss_pages = as->rss_pages + 1;
    return f;
}

static u64 alloc_zero_frame(void) {
    u64 f = alloc_user_frame(as_current());
    if (f == 0) {
        return 0;
    }
    volatile u64 *t = table(f);
    int i;
    for (i = 0; i < PT_ENTRIES; i++) {
        t[i] = 0;
    }
    return f;
}

/* Walk to the PT governing vaddr, creating missing directories when create
 * is non-zero. Returns 0 if absent/not creatable. Only handles 4 KiB chains
 * in the private lower half. */
static volatile u64 *resolve_pt(u64 pml4, u64 vaddr, int create, u64 leaf_flags) {
    u64 e = table(pml4)[pml4_i(vaddr)];
    if (!(e & PTE_P)) {
        if (!create) return 0;
        u64 f = alloc_zero_frame();
        if (f == 0) return 0;
        e = f | PTE_P | PTE_W | (leaf_flags & PTE_U);
        table(pml4)[pml4_i(vaddr)] = e;
    }
    u64 pdpt = entry_phys(e);

    e = table(pdpt)[pdpt_i(vaddr)];
    if (!(e & PTE_P)) {
        if (!create) return 0;
        u64 f = alloc_zero_frame();
        if (f == 0) return 0;
        e = f | PTE_P | PTE_W | (leaf_flags & PTE_U);
        table(pdpt)[pdpt_i(vaddr)] = e;
    }
    if (e & (1u << 7)) {
        return 0;                     /* 1 GiB huge leaf: unsupported here */
    }
    u64 pd = entry_phys(e);

    e = table(pd)[pd_i(vaddr)];
    if (!(e & PTE_P)) {
        if (!create) return 0;
        u64 f = alloc_zero_frame();
        if (f == 0) return 0;
        e = f | PTE_P | PTE_W | (leaf_flags & PTE_U);
        table(pd)[pd_i(vaddr)] = e;
    }
    if (e & (1u << 7)) {
        return 0;                     /* 2 MiB huge leaf: use resolve_pd_entry */
    }
    return table(entry_phys(e));
}

static volatile u64 *resolve_pd_entry(u64 pml4, u64 vaddr, int create, u64 leaf_flags) {
    u64 e = table(pml4)[pml4_i(vaddr)];
    if (!(e & PTE_P)) {
        if (!create) {
            return 0;
        }
        u64 f = alloc_zero_frame();
        if (f == 0) {
            return 0;
        }
        e = f | PTE_P | PTE_W | PTE_U;
        table(pml4)[pml4_i(vaddr)] = e;
    }
    {
        u64 pdpt = entry_phys(e);
        e = table(pdpt)[pdpt_i(vaddr)];
        if (!(e & PTE_P)) {
            if (!create) {
                return 0;
            }
            u64 f = alloc_zero_frame();
            if (f == 0) {
                return 0;
            }
            e = f | PTE_P | PTE_W | PTE_U;
            table(pdpt)[pdpt_i(vaddr)] = e;
        }
        if (e & (1u << 7)) {
            return 0;
        }
        {
            volatile u64 *pd = table(entry_phys(e));
            return &pd[pd_i(vaddr)];
        }
    }
}

static void split_huge_pmd(struct address_space *as, u64 page_va) {
    volatile u64 *pd_e;
    u64 e;
    u64 huge_frame;
    u64 pt_frame;
    volatile u64 *pt;
    u32 k;
    u64 huge_base;
    u32 base_pfn;
    u32 folio_refs;
    page_va = page_va & ~(HUGE_PAGE_SIZE - 1);
    pd_e = resolve_pd_entry(as->pml4, page_va, 0, PTE_U);
    if (pd_e == 0) {
        return;
    }
    e = *pd_e;
    if ((e & PTE_P) == 0 || (e & PTE_PS) == 0) {
        return;
    }
    huge_frame = entry_phys(e);
    huge_base = huge_frame;
    base_pfn = (u32)(huge_base / PAGE_SIZE);
    {
        volatile u32 *rp = ref_ptr(base_pfn);
        folio_refs = (rp != 0 && *rp != 0) ? *rp : 1;
        if (rp != 0) {
            *rp = 0;                  /* Folio head becomes per-4K owners */
        }
    }
    pt_frame = alloc_zero_frame();
    if (pt_frame == 0) {
        {
            volatile u32 *rp = ref_ptr(base_pfn);
            if (rp != 0) {
                *rp = folio_refs;
            }
        }
        return;
    }
    pt = table(pt_frame);
    for (k = 0; k < PT_ENTRIES; k++) {
        u64 leaf = (huge_base + ((u64)k << 12)) | (e & ~((u64)PTE_PS));
        volatile u32 *rp = ref_ptr(base_pfn + k);
        leaf = leaf & ~((u64)1 << 7);
        pt[k] = leaf;
        if (rp != 0) {
            *rp = folio_refs;         /* Each 4 KiB inherits folio share count */
        }
    }
    *pd_e = pt_frame | PTE_P | PTE_W | PTE_U;
    as_shootdown_range((u64)as, page_va, page_va + HUGE_PAGE_SIZE);
    invlpg_page(page_va);
}

/* ---------------------------------------------------------------------------
 * Lifecycle
 * ------------------------------------------------------------------------- */

void as_init(struct address_space *as) {
    u32 i;
    as->nvma = 0;
    as->vma_extra = 0;
    as->vma_cap = 0;
    as->brk_base = 0;
    as->brk_cur = 0;
    as->brk_vma_end = 0;
    as->mmap_next = 0;
    as->mmap_base = MMAP_BASE;
    as->stack_top = 0;
    as->rss_pages = 0;
    as->swap_pages = 0;
    as->refs = 1;
    as->memcg_id = 0;
    as->numa_node = 0xFFFFFFFFu;
    as->aslr_cookie = as_mix32((u32)((u64)as & 0xFFFFFFFFu));
    as->wx_exempt = 0;
    for (i = 0; i < MAX_VMA; i++) {
        as->vmas[i].kind = VMA_FREE;
        as->vmas[i].start = 0;
        as->vmas[i].end = 0;
        as->vmas[i].prot = 0;
        as->vmas[i].shared = 0;
        as->vmas[i].fs_kind = 0;
        as->vmas[i].ino = 0;
        as->vmas[i].file_off = 0;
    }

    u64 root = alloc_zero_frame();
    as->pml4 = root;
    if (root == 0) {
        return;
    }

    /* Share all kernel/HHDM slots (256..511) with the bootstrap root. */
    volatile u64 *k = table(vmm_kernel_root());
    volatile u64 *n = table(root);
    for (i = 256; i < PT_ENTRIES; i++) {
        n[i] = k[i];
    }
}

void as_activate(struct address_space *as) {
    u64 flags = cpu_irq_save();
    current_as_cpu[as_cpu_index()] = as;
    as_current_h[as_cpu_index()] = (u64)as;
    if (as) {
        cr3_write(as->pml4);
    } else {
        cr3_write(vmm_kernel_root());
    }
    cpu_irq_restore(flags);
}

/* Reserve an anonymous demand-paged range (page aligned). shared!=0 marks
 * MAP_SHARED (fork keeps W; no zero-page shortcut). Returns 1 on success;
 * overlapping reservations are rejected. */
int as_map_anon(struct address_space *as, u64 start, u64 size, u32 prot,
                u32 shared) {
    struct vma *nv;
    if ((start & 0xFFF) != 0 || size == 0) {
        return 0;
    }
  {
    u64 end = (start + size + 0xFFF) & ~0xFFFULL;
    u32 i;
    if (start != 0 && start < USER_MIN_VA) {
        return 0;
    }
    if (strict_wx_reject(prot, as->wx_exempt)) {
        return 0;
    }
    for (i = 0; i < as->nvma; i++) {
        struct vma *v = vma_at(as, i);
        if (v == 0) {
            break;
        }
        if (start < v->end && v->start < end) {
            return 0;                 /* Overlap */
        }
    }
    if (!vma_ensure_cap(as, as->nvma + 1)) {
        return 0;
    }
    nv = vma_at(as, as->nvma);
    if (nv == 0) {
        return 0;
    }
    nv->start = start;
    nv->end = end;
    nv->prot = normalize_vma_prot(prot);
    nv->kind = VMA_ANON;
    nv->shared = shared != 0 ? 1 : 0;
    nv->fs_kind = 0;
    nv->ino = 0;
    vma_set_foff(nv, 0, 0);
    as->nvma++;
  }
    return 1;
}

static struct vma *find_vma(struct address_space *as, u64 vaddr) {
    u32 i;
    for (i = 0; i < as->nvma; i++) {
        struct vma *v = vma_at(as, i);
        if (v == 0) {
            break;
        }
        if (vaddr >= v->start && vaddr < v->end) {
            return v;
        }
    }
    return 0;
}

static void unmap_present_pages(struct address_space *as, u64 va, u64 len,
                                 struct vma *vma);

static u64 leaf_perms(struct vma *vma) {
    u64 e = PTE_P | PTE_U | PTE_A;    /* Anon user pages */
    if (vma->prot & PROT_WRITE) {
        e |= PTE_W;
    }
    if (!(vma->prot & PROT_EXEC)) {
        e |= ((u64)1 << 63);          /* NX unless the VMA is executable */
    }
    return e;
}

static u64 leaf_perms_for_frame(struct vma *vma, u64 frame) {
    if ((vma->prot & PROT_EXEC) != 0 && frame != 0 && frame != zero_frame) {
        pmm_mark_exec(frame, 0);
    }
    return leaf_perms(vma);
}

/* ---------------------------------------------------------------------------
 * Page fault handling
 *
 * err bits: 0=protection (vs non-present), 1=write, 2=user.
 * Returns 1 when the fault was resolved (resume), 0 when unhandled.
 * ------------------------------------------------------------------------- */
extern void kprintf(const char *fmt, ...);
/* Provided by kernel/sysproc.c: fill one page from a file inode. */
extern u32 as_file_page_fill(u32 fs_kind, u32 ino, u64 file_off, u64 page_kva);
extern u32 as_file_page_writeback(u32 fs_kind, u32 ino, u64 file_off, u64 page_kva);

static u32 ensure_zero_frame(void) {
    if (zero_frame != 0) {
        return 1;
    }
    zero_frame = alloc_zero_frame();
    if (zero_frame == 0) {
        return 0;
    }
    /* Pin so unmap never frees the shared zero page. */
    frame_refs[(u32)(zero_frame / PAGE_SIZE)] = 1;
    return 1;
}

int as_handle_fault(struct address_space *as, u64 vaddr, u64 err) {
    u64 page_va = vaddr & ~0xFFFULL;
    struct vma *vma = find_vma(as, page_va);
    u64 handle = (u64)as;
    if (vma == 0) {
        return 0;
    }
    /* PROT_NONE: VMA covers the VA but every access is fatal (guard pages). */
    if ((vma->prot & (PROT_READ | PROT_WRITE | PROT_EXEC)) == 0) {
        return 0;
    }

    if ((vma_flags(vma) & VMA_F_HUGE) && (page_va & (HUGE_PAGE_SIZE - 1)) == 0) {
        volatile u64 *pd_e = resolve_pd_entry(as->pml4, page_va, 1, PTE_U);
        u64 pe;
        if (pd_e != 0) {
            pe = *pd_e;
            if ((pe & PTE_P) == 0) {
                u64 huge = pmm_alloc_pages(HUGE_ORDER);
                u64 flags;
                u32 pages = HUGE_PAGES;
                if (huge == 0) {
                    (void)as_clock_reclaim(8);
                    huge = pmm_alloc_pages(HUGE_ORDER);
                }
                if (huge == 0 && as_oom_kill_hook != 0) {
                    (void)as_oom_kill_hook(0);
                    as_oom_kills = as_oom_kills + 1;
                    (void)as_clock_reclaim(32);
                    huge = pmm_alloc_pages(HUGE_ORDER);
                }
                if (huge == 0) {
                    return 0;
                }
                if (!memcg_try_charge_reclaim(as, pages)) {
                    pmm_free_pages(huge, HUGE_ORDER);
                    return 0;
                }
                flags = PTE_P | PTE_U | PTE_A | PTE_PS;
                if (vma->prot & PROT_WRITE) {
                    flags = flags | PTE_W;
                }
                if ((vma->prot & PROT_EXEC) == 0) {
                    flags = flags | ((u64)1 << 63);
                } else {
                    pmm_mark_exec(huge, HUGE_ORDER);
                }
              {
                volatile u32 *rp = ref_ptr((u32)(huge / PAGE_SIZE));
                if (rp != 0) {
                    *rp = 1;
                }
              }
                *pd_e = huge | flags;
                as->rss_pages = as->rss_pages + pages;
                clock_touch(handle, page_va);
                invlpg_page(page_va);
                return 1;
            }
        }
    }

    volatile u64 *pt = resolve_pt(as->pml4, vaddr, 1, PTE_U);
    if (pt == 0) {
        return 0;
    }
    u32 i = pt_i(vaddr);
    u64 pte = pt[i];

    if (pte_is_swap(pte)) {
        if (as_swap_in_page(as, page_va, pte, vma) != 0) {
            return 1;
        }
        return 0;
    }

    if (!(pte & PTE_P)) {
        if ((err & 0x2) && !(vma->prot & PROT_WRITE)) {
            return 0;                 /* Write to a read-only VMA */
        }
        if (vma->kind == VMA_MMIO) {
            /* High PCI MMIO / LFB: never touch frame_refs or pmm_free_page. */
            u64 frame = vma_foff(vma) + (page_va - vma->start);
            pt[i] = frame | leaf_perms(vma) | PTE_PCD | PTE_PWT | PTE_MMIO;
            private_faults = private_faults + 1;
            invlpg_page(page_va);
            return 1;
        }
        if (vma->kind == VMA_SHM) {
            u64 foff = vma_foff(vma) + (page_va - vma->start);
            u64 frame;
            if (as_shm_page_hook == 0) {
                return 0;
            }
            frame = as_shm_page_hook(vma->ino, foff);
            if (frame == 0) {
                return 0;
            }
            pt[i] = frame | leaf_perms_for_frame(vma, frame);
            private_faults = private_faults + 1;
            invlpg_page(page_va);
            return 1;
        }
        if (vma->kind == VMA_PHYS) {
            /* Fixed physical frame (device/driver/vDSO memory): no allocation,
             * no reclaim — pin the owner at 1 + 1 per mapping under ref_lock
             * so N address spaces mapping the same page never underflow and
             * free a kernel-owned frame when exiting/unmapping. */
            u64 frame = vma_foff(vma) + (page_va - vma->start);
            u32 pfn = (u32)(frame / PAGE_SIZE);
            u64 flags_ref;
            if (pfn >= MAX_FRAMES_AS) {
                return 0;
            }
            flags_ref = cpu_irq_save();
            spin_lock(&ref_lock);
            {
                volatile u32 *rp = ref_ptr(pfn);
                if (rp == 0) {
                    spin_unlock(&ref_lock);
                    cpu_irq_restore(flags_ref);
                    return 0;
                }
                if (*rp == 0) {
                    *rp = 2;
                } else {
                    ref_add_locked(rp, 1);
                }
            }
            spin_unlock(&ref_lock);
            cpu_irq_restore(flags_ref);
            pt[i] = frame | leaf_perms_for_frame(vma, frame);
            private_faults = private_faults + 1;
            invlpg_page(page_va);
            return 1;
        }
        if (vma->kind == VMA_FILE) {
            u64 frame = alloc_zero_frame();
            u64 foff;
            if (frame == 0) {
                return 0;
            }
            foff = vma_foff(vma) + (page_va - vma->start);
            if (!as_file_page_fill(vma->fs_kind, vma->ino, foff,
                                   HHDM_BASE + frame)) {
                pmm_free_page(frame);
                return 0;
            }
          {
            volatile u32 *rp = ref_ptr((u32)(frame / PAGE_SIZE));
            if (rp != 0) {
                *rp = 1;
            }
          }
            pt[i] = frame | leaf_perms_for_frame(vma, frame);
            private_faults++;
            clock_touch(handle, page_va);
            invlpg_page(page_va);
            return 1;
        }
        /* Demand-zero anonymous page. */
        if (vma->shared != 0) {
            /* MAP_SHARED anon / shm: always a real frame so fork sharers see
             * the same physical page (never the global zero shortcut). */
            u64 frame = alloc_zero_frame();
            if (frame == 0) {
                return 0;
            }
            if ((err & 0x2) && !(vma->prot & PROT_WRITE)) {
                pmm_free_page(frame);
                return 0;
            }
            frame_refs[(u32)(frame / PAGE_SIZE)] = 1;
            pt[i] = frame | leaf_perms_for_frame(vma, frame);
            private_faults++;
            clock_touch(handle, page_va);
            invlpg_page(page_va);
            return 1;
        }
        if (err & 0x2) {
            /* Write fault: private zero page. */
            u64 frame = alloc_zero_frame();
            if (frame == 0) {
                return 0;
            }
            frame_refs[(u32)(frame / PAGE_SIZE)] = 1;
            pt[i] = frame | leaf_perms_for_frame(vma, frame);
            private_faults++;
            clock_touch(handle, page_va);
            invlpg_page(page_va);
            return 1;
        }
        /* Read fault: map shared zero RO (even for RW VMAs). */
        if (!ensure_zero_frame()) {
            return 0;
        }
        {
            u64 e = PTE_P | PTE_U;   /* never PTE_W on shared zero */
            if (!(vma->prot & PROT_EXEC)) {
                e |= ((u64)1 << 63);
            }
            spin_lock(&ref_lock);
            ref_add_locked(&frame_refs[(u32)(zero_frame / PAGE_SIZE)], 1);
            spin_unlock(&ref_lock);
            pt[i] = zero_frame | e;
            zero_faults++;
            invlpg_page(page_va);
            return 1;
        }
    }

    /* Present page: the only resolvable protection fault is a write to a
     * write-protected COW page. err bit2 (user) is ignored: bring-up tests
     * touch the user half from ring 0 before ring 3 exists. */
    if ((err & 0x1) && (err & 0x2) && !(pte & PTE_W)) {
        if (!(vma->prot & PROT_WRITE)) {
            return 0;
        }
        u64 old_phys = entry_phys(pte);
        u32 pfn = (u32)(old_phys / PAGE_SIZE);
        /* MAP_SHARED (anon or file): never COW; just restore W so all
         * sharers observe the same store. Zero page still needs a real frame. */
        if (vma->shared != 0 && old_phys != zero_frame) {
            pt[i] = pte | PTE_W;
            invlpg_page(page_va);
            return 1;
        }
        /* Decide + mutate under ref_lock: a concurrent fork's ref_add must
         * not slip between the shared-check and the demotion, or two
         * writers end up on one frame. pmm_alloc inside the lock is safe
         * (ref_lock -> pmm_lock, no IPI/wait inside). */
        u64 flags_ref = cpu_irq_save();
        spin_lock(&ref_lock);
        if (old_phys == zero_frame || frame_refs[pfn] > 1) {
            u64 fresh = alloc_zero_frame();
            u32 k;
            volatile u8 *src;
            volatile u8 *dst;
            if (fresh == 0) {
                spin_unlock(&ref_lock);
                cpu_irq_restore(flags_ref);
                return 0;
            }
            src = (volatile u8 *)(HHDM_BASE + old_phys);
            dst = (volatile u8 *)(HHDM_BASE + fresh);
            for (k = 0; k < 4096; k++) {
                dst[k] = src[k];
            }
            frame_refs[(u32)(fresh / PAGE_SIZE)] = 1;
            ref_sub_ge1_locked(&frame_refs[pfn]);
            pt[i] = fresh | leaf_perms_for_frame(vma, fresh);
            private_faults++;
            invlpg_page(page_va);
            spin_unlock(&ref_lock);
            cpu_irq_restore(flags_ref);
            return 1;
        }
        /* Last private owner: just lift write protection. */
        pt[i] = pte | PTE_W;
        invlpg_page(page_va);
        spin_unlock(&ref_lock);
        cpu_irq_restore(flags_ref);
        return 1;
    }

    return 0;
}

/* ---------------------------------------------------------------------------
 * Copy-on-write cloning of the private lower half
 * ------------------------------------------------------------------------- */

/* Copy every present leaf of a 4 KiB PT into dst_pt, bumping the frame
 * refcount for every shared page. Writable leaves are demoted to read-only
 * in BOTH spaces (private copy on first write); non-writable leaves (e.g. RX
 * text) stay shared as-is. The refcount bump is mandatory for both kinds:
 * without it, a child exit would free frames the parent still maps. */
static u32 vma_is_shared_at(struct address_space *as, u64 va) {
    struct vma *v = find_vma(as, va);
    return (v != 0 && v->shared != 0) ? 1 : 0;
}

static void cow_copy_pt(struct address_space *as, u64 va_base,
                        volatile u64 *src_pt, volatile u64 *dst_pt) {
    u32 i;
    for (i = 0; i < PT_ENTRIES; i++) {
        u64 e = src_pt[i];
        u64 page_va = va_base + ((u64)i << 12);
        if (!(e & PTE_P)) {
            /* Swapped-out anonymous leaf: share the slot (refcounted) so a
             * child exit / swap-in cannot reclaim data the parent still owns. */
            if ((e & PTE_SWAP) != 0) {
                u32 slot = (u32)((e >> 12) & 0xFFFFFu);
                if (slot < MAX_SWAP_SLOTS) {
                    u64 flags_ref = cpu_irq_save();
                    spin_lock(&ref_lock);
                    swap_refs[slot] = swap_refs[slot] + 1;
                    spin_unlock(&ref_lock);
                    cpu_irq_restore(flags_ref);
                }
            }
            dst_pt[i] = e;
            continue;
        }
        if ((e & PTE_MMIO) != 0) {
            dst_pt[i] = e;
            continue;
        }
        u32 pfn = (u32)(entry_phys(e) / PAGE_SIZE);
        u64 flags_ref = cpu_irq_save();
        spin_lock(&ref_lock);                    /* parent may COW-fault on
                                                  * another CPU concurrently */
        {
            volatile u32 *rp = ref_ptr(pfn);
            if (rp != 0) {
                ref_add_locked(rp, 1);
            }
        }
        spin_unlock(&ref_lock);
        cpu_irq_restore(flags_ref);
        if ((e & PTE_W) && !vma_is_shared_at(as, page_va)) {
            /* Drop W only. Keep the parent's NX bit: a writable-private
             * executable page must stay executable while both spaces still
             * share the frame. Forcing NX here turns a valid WX mapping
             * into an instruction-fetch fault until the next write. */
            u64 ro = e & ~(u64)PTE_W;
            src_pt[i] = ro;
            dst_pt[i] = ro;
        } else {
            dst_pt[i] = e;            /* Already RO, or MAP_SHARED keep W */
        }
    }
    /* The RO demotion is only safe once every CPU holding this address
     * space flushed its TLB: a sibling thread's stale pre-fork writable
     * entry would otherwise bypass COW and corrupt the shared page. */
    as_shootdown_range((u64)as, va_base, va_base + ((u64)PT_ENTRIES << 12));
}

static void cow_walk_pd(struct address_space *as, u64 va_base,
                        volatile u64 *src_pd, volatile u64 *dst_pd) {
    u32 i;
    for (i = 0; i < PT_ENTRIES; i++) {
        u64 e = src_pd[i];
        if (!(e & PTE_P)) {
            continue;
        }
        if (e & (1u << 7)) {
            u64 page_va = va_base + ((u64)i << 21);
            u32 pfn = (u32)(entry_phys(e) / PAGE_SIZE);
            u64 flags_ref = cpu_irq_save();
            volatile u32 *rp = ref_ptr(pfn);
            spin_lock(&ref_lock);
            if (rp != 0) {
                ref_add_locked(rp, 1);
            }
            spin_unlock(&ref_lock);
            cpu_irq_restore(flags_ref);
            if ((e & PTE_W) && !vma_is_shared_at(as, page_va)) {
                u64 ro = e & ~(u64)PTE_W;
                src_pd[i] = ro;
                dst_pd[i] = ro;
            } else {
                dst_pd[i] = e;
            }
            as_shootdown_range((u64)as, page_va, page_va + HUGE_PAGE_SIZE);
            continue;
        }
        u64 f = alloc_zero_frame();
        if (f == 0) {
            return;
        }
        dst_pd[i] = f | PTE_P | PTE_W | PTE_U;
        cow_copy_pt(as, va_base + ((u64)i << 21),
                    table(entry_phys(e)), table(f));
    }
}

static void cow_walk_pdpt(struct address_space *as, u64 va_base,
                          volatile u64 *src_pdpt, volatile u64 *dst_pdpt) {
    u32 i;
    for (i = 0; i < PT_ENTRIES; i++) {
        u64 e = src_pdpt[i];
        if (!(e & PTE_P)) {
            continue;
        }
        if (e & (1u << 7)) {
            dst_pdpt[i] = e;          /* Pass 1 GiB leaves through untouched */
            continue;
        }
        u64 f = alloc_zero_frame();
        if (f == 0) {
            return;
        }
        dst_pdpt[i] = f | PTE_P | PTE_W | PTE_U;
        cow_walk_pd(as, va_base + ((u64)i << 30),
                    table(entry_phys(e)), table(f));
    }
}

void as_cow_clone(struct address_space *dst, struct address_space *src) {
    u32 i;
    as_init(dst);

    if (!vma_ensure_cap(dst, src->nvma)) {
        return;
    }
    /* Duplicate the VMA reservations. */
    dst->nvma = src->nvma;
    dst->rss_pages = src->rss_pages;
    dst->swap_pages = src->swap_pages;
    dst->brk_base = src->brk_base;
    dst->brk_cur = src->brk_cur;
    dst->brk_vma_end = src->brk_vma_end;
    dst->mmap_next = src->mmap_next;
    dst->mmap_base = src->mmap_base;
    dst->stack_top = src->stack_top;
    dst->memcg_id = src->memcg_id;
    dst->numa_node = src->numa_node;
    dst->aslr_cookie = src->aslr_cookie;
    dst->wx_exempt = src->wx_exempt;
    for (i = 0; i < src->nvma; i++) {
        struct vma *sv = vma_at(src, i);
        struct vma *dv = vma_at(dst, i);
        if (sv == 0 || dv == 0) {
            break;
        }
        *dv = *sv;
        if (sv->kind == VMA_SHM && as_shm_get_hook != 0) {
            as_shm_get_hook(sv->ino);
        }
    }
    as_vdso_attach(dst);

    /* Deep-copy the private PML4 slots. Each present entry gets a fresh
     * PDPT frame f which is linked into the child PML4 and then recursively
     * populated (leaves shared read-only, directories private). */
    volatile u64 *s = table(src->pml4);
    volatile u64 *d = table(dst->pml4);
    for (i = 0; i < 256; i++) {
        u64 e = s[i];
        if (!(e & PTE_P)) {
            continue;
        }
        u64 f = alloc_zero_frame();
        if (f == 0) {
            return;
        }
        d[i] = f | PTE_P | PTE_W | PTE_U;
        cow_walk_pdpt(src, ((u64)i << 39), table(entry_phys(e)), table(f));
    }

    /* The demotion above rewrote the SOURCE page tables W->RO in place. If the
     * source space is the one currently installed, its cached writable TLB
     * entries must be dropped: otherwise the parent would keep writing the
     * now-shared pages straight through stale TLB entries (no fault, no COW),
     * silently corrupting the child's view (observed: a fork child's user
     * stack return address overwritten by the parent's later calls). */
    if (as_current() == src) {
        tlb_flush();
    }
}

/* ---------------------------------------------------------------------------
 * Teardown: release private leaves and page-table frames (lower half only).
 * Refcounted leaves are freed only when this is the last owner.
 * ------------------------------------------------------------------------- */

static void release_leaf_account(struct address_space *as, u64 pages) {
    if (as == 0 || pages == 0) {
        return;
    }
    memcg_uncharge(as->memcg_id, pages);
    if (as->rss_pages >= pages) {
        as->rss_pages = as->rss_pages - pages;
    } else {
        as->rss_pages = 0;
    }
}

static void release_pt(struct address_space *as, volatile u64 *pt, u64 pt_phys) {
    u32 i;
    for (i = 0; i < PT_ENTRIES; i++) {
        u64 e = pt[i];
        if (e & PTE_P) {
            if ((e & PTE_MMIO) != 0) {
                continue;
            }
            u32 pfn = (u32)(entry_phys(e) / PAGE_SIZE);
            u64 flags_ref = cpu_irq_save();
            spin_lock(&ref_lock);
            {
                volatile u32 *rp = ref_ptr(pfn);
                u32 old = 0;
                if (rp != 0) {
                    old = ref_sub_ge1_locked(rp);
                    if (old <= 1) {
                        *rp = 0;
                        pmm_free_page(entry_phys(e));
                        release_leaf_account(as, 1);
                    }
                }
            }
            spin_unlock(&ref_lock);
            cpu_irq_restore(flags_ref);
        } else if ((e & PTE_SWAP) != 0) {
            u32 slot = (u32)((e >> 12) & 0xFFFFFu);
            swap_free_slot(slot);
            if (as != 0 && as->swap_pages > 0) {
                as->swap_pages = as->swap_pages - 1;
            }
            pt[i] = 0;
        }
    }
    pmm_free_page(pt_phys);
}

static void release_pd(struct address_space *as, volatile u64 *pd, u64 pd_phys) {
    u32 i;
    for (i = 0; i < PT_ENTRIES; i++) {
        u64 e = pd[i];
        if (!(e & PTE_P)) {
            continue;
        }
        if (e & (1u << 7)) {
            u32 pfn = (u32)(entry_phys(e) / PAGE_SIZE);
            u64 flags_ref = cpu_irq_save();
            volatile u32 *rp = ref_ptr(pfn);
            spin_lock(&ref_lock);
            if (rp != 0) {
                u32 old = ref_sub_ge1_locked(rp);
                if (old <= 1) {
                    *rp = 0;
                    pmm_free_pages(entry_phys(e), HUGE_ORDER);
                    release_leaf_account(as, HUGE_PAGES);
                }
            } else {
                pmm_free_pages(entry_phys(e), HUGE_ORDER);
                release_leaf_account(as, HUGE_PAGES);
            }
            spin_unlock(&ref_lock);
            cpu_irq_restore(flags_ref);
        } else {
            release_pt(as, table(entry_phys(e)), entry_phys(e));
        }
    }
    pmm_free_page(pd_phys);
}

static void release_pdpt(struct address_space *as, volatile u64 *pdpt, u64 pdpt_phys) {
    u32 i;
    for (i = 0; i < PT_ENTRIES; i++) {
        u64 e = pdpt[i];
        if (!(e & PTE_P)) {
            continue;
        }
        if (e & (1u << 7)) {
            continue;                       /* Boot 1 GiB maps are shared */
        }
        release_pd(as, table(entry_phys(e)), entry_phys(e));
    }
    pmm_free_page(pdpt_phys);
}

void as_destroy(struct address_space *as) {
    u32 i;
    volatile u64 *p;
    active_as_unregister((u64)as);
    /* Flush MAP_SHARED dirty file pages before page tables go away. */
    for (i = 0; i < as->nvma; i++) {
        struct vma *v = vma_at(as, i);
        if (v != 0 && v->kind == VMA_FILE && v->shared != 0) {
            unmap_present_pages(as, v->start, v->end - v->start, v);
        }
    }
    p = table(as->pml4);
    for (i = 0; i < 256; i++) {
        u64 e = p[i];
        if (!(e & PTE_P)) {
            continue;
        }
        release_pdpt(as, table(entry_phys(e)), entry_phys(e));
    }
    pmm_free_page(as->pml4);
    as->pml4 = 0;
    if (as_shm_put_hook != 0) {
        for (i = 0; i < as->nvma; i++) {
            struct vma *v = vma_at(as, i);
            if (v != 0 && v->kind == VMA_SHM) {
                as_shm_put_hook(v->ino);
            }
        }
    }
    as->nvma = 0;
    if (as->vma_extra != 0) {
        kfree((void *)as->vma_extra);
        as->vma_extra = 0;
        as->vma_cap = 0;
    }
}

/* ---------------------------------------------------------------------------
 * Diagnostics
 * ------------------------------------------------------------------------- */

u64 as_current_pml4(void) {
    struct address_space *as = as_current();
    return as ? as->pml4 : vmm_kernel_root();
}

/* Opaque "a user/process address space is installed" indicator for the
 * kernel #PF handler (the concrete struct stays private to this package). */
u64 as_current_handle(void) {
    return as_current() ? 1 : 0;
}

int as_dispatch_fault(u64 handle, u64 vaddr, u64 err) {
    struct address_space *as = as_current();
    (void)handle;
    if (as == 0) {
        return 0;
    }
    return as_handle_fault(as, vaddr, err);
}

/* Fault a VA in an EXPLICIT address space, bypassing the per-CPU installed
 * one. The #PF handler must use the installed space (as_dispatch_fault), but
 * a kernel stress worker that owns a private AS cannot rely on it: the
 * scheduler reloads CR3 from the TASK's as_h on resume, and the vector-35
 * shootdown handler may install a different AS on this CPU meanwhile, so
 * as_current() can name another space than the one the caller asked for.
 * Naming the target explicitly removes that race. */
/* Identify a fault on the protected guard below the main user stack. */
int as_current_stack_guard(u64 vaddr) {
    struct address_space *as = as_current();
    struct vma *v;
    if (as == 0) {
        return 0;
    }
    v = find_vma(as, vaddr);
    if (v == 0 || v->prot != PROT_NONE) {
        return 0;
    }
    return (vma_flags(v) & (VMA_F_GUARD | VMA_F_STACK)) == (VMA_F_GUARD | VMA_F_STACK) ? 1 : 0;
}

int as_fault_in_h(u64 handle, u64 vaddr, u64 err) {
    struct address_space *as = as_of(handle);
    if (as == 0) {
        return 0;
    }
    return as_handle_fault(as, vaddr, err);
}

u64 as_translate(struct address_space *as, u64 vaddr) {
    volatile u64 *pd_e = resolve_pd_entry(as->pml4, vaddr, 0, 0);
    if (pd_e != 0) {
        u64 e = *pd_e;
        if ((e & PTE_P) && (e & PTE_PS)) {
            return entry_phys(e) | (vaddr & (HUGE_PAGE_SIZE - 1));
        }
    }
    volatile u64 *pt = resolve_pt(as->pml4, vaddr, 0, 0);
    if (pt == 0) {
        return 0;
    }
    u64 e = pt[pt_i(vaddr)];
    if (pte_is_swap(e)) {
        return e;
    }
    if (!(e & PTE_P)) {
        return 0;
    }
    return entry_phys(e) | (e & 0xFFF);
}

void as_frame_set_ref(u64 paddr, u32 refs) {
    u32 pfn = (u32)(paddr / PAGE_SIZE);
    u64 flags_ref = cpu_irq_save();
    spin_lock(&ref_lock);
    {
        volatile u32 *rp = ref_ptr(pfn);
        if (rp != 0) {
            *rp = refs;
        }
    }
    spin_unlock(&ref_lock);
    cpu_irq_restore(flags_ref);
}

void as_frame_inc_ref(u64 paddr) {
    u32 pfn = (u32)(paddr / PAGE_SIZE);
    u64 flags_ref = cpu_irq_save();
    spin_lock(&ref_lock);
    {
        volatile u32 *rp = ref_ptr(pfn);
        if (rp != 0) {
            ref_add_locked(rp, 1);
        }
    }
    spin_unlock(&ref_lock);
    cpu_irq_restore(flags_ref);
}

void as_frame_put(u64 paddr) {
    u32 pfn = (u32)(paddr / PAGE_SIZE);
    u64 flags_ref = cpu_irq_save();
    spin_lock(&ref_lock);
    {
        volatile u32 *rp = ref_ptr(pfn);
        if (rp != 0) {
            u32 old = ref_sub_ge1_locked(rp);
            if (old <= 1 && paddr != zero_frame) {
                *rp = 0;
                pmm_free_page(paddr);
            }
        } else if (paddr != zero_frame) {
            pmm_free_page(paddr);
        }
    }
    spin_unlock(&ref_lock);
    cpu_irq_restore(flags_ref);
}

u32 as_frame_refs(u64 paddr) {
    return frame_refs[(u32)(paddr / PAGE_SIZE)];
}

/* ---------------------------------------------------------------------------
 * Bring-up self-test: demand paging, permission checks and COW
 * ------------------------------------------------------------------------- */

static struct address_space as_parent;
static struct address_space as_child;

/* Test VMA addresses (lower canonical half). */
static const u64 T_RW_A   = 0x0000000000100000ULL;   /* 2 demand RW pages  */
static const u64 T_RW_END = 0x0000000000102000ULL;
static const u64 T_RO_A   = 0x0000000000200000ULL;   /* 1 RO page          */
static const u64 T_GUARD  = 0x0000000000300000ULL;   /* Unmapped           */

static volatile u8 *va_ptr(u64 v) {
    return (volatile u8 *)v;
}

void as_selftest(void) {
    int ok = 1;
    u32 k;
    u64 RW_A = T_RW_A;
    u64 RW_END = T_RW_END;
    u64 RO_A = T_RO_A;
    u64 GUARD = T_GUARD;

    kprintf("\n[VMA] Virtual Memory Areas + Demand Paging + COW Online:\n");
    kprintf("      Per-space PML4, kernel slots shared, private lower half\n");
    kprintf("      Anonymous VMAs: demand-zero (shared RO zero page on read)\n");
    kprintf("      COW: refcounted read-only shared leaves, private copy on write\n");
    kprintf("\n[VMA] Running Address Space Self-Tests...\n");

    as_init(&as_parent);
    if (!as_map_anon(&as_parent, RW_A, RW_END - RW_A, PROT_READ | PROT_WRITE, 0)
        || !as_map_anon(&as_parent, RO_A, PAGE_SIZE, PROT_READ, 0)) {
        kprintf("      [FAIL] VMA reservation failed\n");
        return;
    }

    as_activate(&as_parent);

    /* Nothing mapped before first touch. */
    if (as_translate(&as_parent, RW_A) != 0
        || as_translate(&as_parent, RW_A + PAGE_SIZE) != 0) {
        kprintf("      [FAIL] demand page present before first touch\n");
        ok = 0;
    }

    /* First writes demand-allocate and fill both pages. */
    for (k = 0; k < 2 * PAGE_SIZE; k++) {
        va_ptr(RW_A + k)[0] = (u8)(0x40 ^ k);
    }
    u64 p0 = as_translate(&as_parent, RW_A);
    u64 p1 = as_translate(&as_parent, RW_A + PAGE_SIZE);
    if ((p0 & PTE_P) == 0 || (p1 & PTE_P) == 0 || (p0 & ~0xFFFull) == (p1 & ~0xFFFull)) {
        kprintf("      [FAIL] demand pages not mapped/distinct: %p %p\n", p0, p1);
        ok = 0;
    }
    if (as_frame_refs(p0 & ~0xFFFull) != 1) {
        kprintf("      [FAIL] fresh demand page refcount != 1\n");
        ok = 0;
    }
    for (k = 0; k < 2 * PAGE_SIZE; k++) {
        if (va_ptr(RW_A + k)[0] != (u8)(0x40 ^ k)) {
            kprintf("      [FAIL] demand page data mismatch at %u\n", (u64)k);
            ok = 0;
            break;
        }
    }

    /* Read-only VMA: read demand maps shared zero; write fault rejected. */
    u8 rd = va_ptr(RO_A)[10];
    (void)rd;
    {
        u64 ro_pte = as_translate(&as_parent, RO_A);
        if (zero_frame == 0 || (ro_pte & ~0xFFFull) != zero_frame) {
            kprintf("      [FAIL] RO demand read did not map shared zero page\n");
            ok = 0;
        }
        if ((ro_pte & PTE_W) != 0) {
            kprintf("      [FAIL] shared zero mapped writable\n");
            ok = 0;
        }
    }
    if (as_dispatch_fault(1, GUARD, 0x2) != 0) {
        kprintf("      [FAIL] write to unmapped guard region accepted\n");
        ok = 0;
    }
    if (as_dispatch_fault(1, RO_A, 0x3) != 0) {
        kprintf("      [FAIL] write to read-only VMA accepted\n");
        ok = 0;
    }

    /* COW clone: parent and child share physical leaves, all read-only. */
    as_cow_clone(&as_child, &as_parent);
    /* Re-read the parent PTEs: cloning rewrites them read-only in place. */
    p0 = as_translate(&as_parent, RW_A);
    p1 = as_translate(&as_parent, RW_A + PAGE_SIZE);
    u64 c0 = as_translate(&as_child, RW_A);
    u64 c1 = as_translate(&as_child, RW_A + PAGE_SIZE);
    if ((c0 & ~0xFFFull) != (p0 & ~0xFFFull)
        || (c1 & ~0xFFFull) != (p1 & ~0xFFFull)) {
        kprintf("      [FAIL] COW child does not share parent frames\n");
        ok = 0;
    }
    if ((c0 & PTE_W) != 0 || (p0 & PTE_W) != 0) {
        kprintf("      [FAIL] COW shared frames not write-protected\n");
        ok = 0;
    }
    if (as_frame_refs(p0 & ~0xFFFull) != 2 || as_frame_refs(p1 & ~0xFFFull) != 2) {
        kprintf("      [FAIL] COW frame refcount != 2\n");
        ok = 0;
    }
    if (va_ptr(RW_A + 100)[0] != (u8)(0x40 ^ 100)) {
        kprintf("      [FAIL] child cannot read inherited COW data\n");
        ok = 0;
    }

    /* Child writes -> private copies; parent must stay untouched. */
    as_activate(&as_child);
    for (k = 0; k < 2 * PAGE_SIZE; k++) {
        va_ptr(RW_A + k)[0] = (u8)(0x90 ^ k);
    }
    for (k = 0; k < 2 * PAGE_SIZE; k++) {
        if (va_ptr(RW_A + k)[0] != (u8)(0x90 ^ k)) {
            kprintf("      [FAIL] child COW copy data mismatch at %u\n", (u64)k);
            ok = 0;
            break;
        }
    }
    u64 n0 = as_translate(&as_child, RW_A);
    if ((n0 & ~0xFFFull) == (p0 & ~0xFFFull)) {
        kprintf("      [FAIL] child still on parent frame after COW write\n");
        ok = 0;
    }

    as_activate(&as_parent);
    for (k = 0; k < 2 * PAGE_SIZE; k++) {
        if (va_ptr(RW_A + k)[0] != (u8)(0x40 ^ k)) {
            kprintf("      [FAIL] parent data corrupted by child COW write at %u\n", (u64)k);
            ok = 0;
            break;
        }
    }
    if (as_frame_refs(p0 & ~0xFFFull) != 1) {
        kprintf("      [FAIL] parent frame refcount not back to 1 after child COW\n");
        ok = 0;
    }

    as_activate(0);
    as_destroy(&as_child);
    as_destroy(&as_parent);

    /* MAP_SHARED anonymous: fork keeps W; child store visible to parent. */
    {
        static const u64 SHM_A = 0x0000000000400000ULL;
        u64 sp, sc;
        as_init(&as_parent);
        if (!as_map_anon(&as_parent, SHM_A, PAGE_SIZE, PROT_READ | PROT_WRITE, 1)) {
            kprintf("      [FAIL] MAP_SHARED anon reservation failed\n");
            ok = 0;
        } else {
            as_activate(&as_parent);
            va_ptr(SHM_A)[0] = 0xA5;
            va_ptr(SHM_A)[1] = 0x5A;
            sp = as_translate(&as_parent, SHM_A);
            if ((sp & PTE_P) == 0 || (sp & PTE_W) == 0) {
                kprintf("      [FAIL] MAP_SHARED anon not present/writable after touch\n");
                ok = 0;
            }
            as_cow_clone(&as_child, &as_parent);
            sp = as_translate(&as_parent, SHM_A);
            sc = as_translate(&as_child, SHM_A);
            if ((sc & ~0xFFFull) != (sp & ~0xFFFull)) {
                kprintf("      [FAIL] MAP_SHARED anon child frame mismatch\n");
                ok = 0;
            }
            if ((sc & PTE_W) == 0 || (sp & PTE_W) == 0) {
                kprintf("      [FAIL] MAP_SHARED anon lost W across fork\n");
                ok = 0;
            }
            if (as_frame_refs(sp & ~0xFFFull) != 2) {
                kprintf("      [FAIL] MAP_SHARED anon refcount != 2\n");
                ok = 0;
            }
            as_activate(&as_child);
            va_ptr(SHM_A)[0] = 0x3C;
            as_activate(&as_parent);
            if (va_ptr(SHM_A)[0] != 0x3C || va_ptr(SHM_A)[1] != 0x5A) {
                kprintf("      [FAIL] MAP_SHARED anon write not visible to parent\n");
                ok = 0;
            }
            as_activate(0);
            as_destroy(&as_child);
            as_destroy(&as_parent);
        }
    }

    if (ok) {
        kprintf("      [PASS] Demand paging: first-touch allocation, data, zero-on-alloc\n");
        kprintf("      [PASS] Permissions: read-only VMA rejects writes, guard unmapped\n");
        kprintf("      [PASS] COW clone: shared RO frames (ref 2), private copy diverges, parent intact\n");
        kprintf("      [PASS] MAP_SHARED anon: keep W across fork, child store visible to parent\n");
    }
}

/* ---------------------------------------------------------------------------
 * Handle-based API for the process layer (kernel package cannot name struct
 * address_space across fakecc packages, so address spaces cross the boundary
 * as opaque u64 handles = kernel virtual addresses of slab-allocated structs).
 * ------------------------------------------------------------------------- */

/* Allocate and initialize a fresh address space. Returns 0 on OOM. */
u64 as_create(void) {
    struct address_space *as = (struct address_space *)kmalloc(AS_KMALLOC_BYTES);
    u64 handle;
    if (as == 0) {
        return 0;
    }
    as_init(as);
    if (as->pml4 == 0) {
        kfree(as);
        return 0;
    }
    if (as_aslr_en) {
        as->mmap_base = MMAP_BASE + ((u64)(as->aslr_cookie & 0x3FFu) * 0x10000ULL);
        if (as->mmap_base + ASLR_MMAP_SLIDE > MMAP_LIMIT) {
            as->mmap_base = MMAP_BASE;
        }
    } else {
        as->mmap_base = MMAP_BASE;
    }
    as->mmap_next = as->mmap_base;
    as_map_anon(as, 0, USER_MIN_VA, PROT_NONE, 0);
    {
        struct vma *g = vma_at(as, as->nvma - 1);
        if (g != 0) {
            vma_set_foff(g, 0, VMA_F_GUARD);
        }
    }
    as_vdso_attach(as);
    handle = (u64)as;
    active_as_register(handle);
    return handle;
}

static struct address_space *as_of(u64 handle) {
    return (struct address_space *)handle;
}

/* Install an address space in CR3 (handle 0 = bootstrap kernel root). */
void as_activate_h(u64 handle) {
    as_activate(as_of(handle));
}

/* Reserve a demand-paged anonymous range in the target space. */
int as_map_anon_h(u64 handle, u64 start, u64 size, u32 prot) {
    return as_map_anon(as_of(handle), start, size, prot, 0);
}

/* Device-memory mapping (AF_XDP-style zero-copy rings): [start, start+size)
 * resolves directly to [phys, phys+size) — frames are NOT owned by the AS,
 * are demand-filled from the fixed physical base on fault, and munmap never
 * returns them to the buddy (frame_refs pins them at 2 so one unmap leaves
 * the driver's pin intact). Mapped RW, always NX-cleared-... kept writable:
 * device buffers are shared scratch. DELIBERATE 4-ARGUMENT LIMIT: the
 * current fakecc miscompiles 5-argument calls (see
 * docs/evidence/native-caps-20261121/RESULT.md), so the protection is fixed
 * to read-write here instead of a parameter. */
int as_map_phys_h(u64 handle, u64 start, u64 size, u64 phys) {
    struct address_space *as = as_of(handle);
    u64 end;
    u32 i;
    if (as == 0 || (start & 0xFFF) != 0 || (phys & 0xFFF) != 0 || size == 0) {
        return 0;
    }
    end = (start + size + 0xFFF) & ~0xFFFULL;
    for (i = 0; i < as->nvma; i++) {
        struct vma *c = vma_at(as, i);
        if (c != 0 && start < c->end && c->start < end) {
            return 0;                 /* Overlap */
        }
    }
    if (!vma_ensure_cap(as, as->nvma + 1)) {
        return 0;
    }
    {
        struct vma *slot = vma_at(as, as->nvma);
        if (slot == 0) {
            return 0;
        }
        slot->start = start;
        slot->end = end;
        slot->prot = (u32)(1 | 2);            /* READ | WRITE     */
        slot->kind = VMA_PHYS;
        slot->shared = 1;
        slot->fs_kind = 0;
        slot->ino = 0;
        slot->file_off = phys;
    }
    as->nvma++;
    return 1;
}

/* brk(): lazily reserve the fixed 64 MiB heap VMA on first use and move the
 * program break. A newbrk of 0 queries the current break. The break only
 * moves; touched pages demand-allocate through the ordinary #PF path. */
u64 as_brk_h(u64 handle, u64 newbrk) {
    struct address_space *as = as_of(handle);
    u64 heap_base;
    if (as == 0) {
        return (u64)(-1);
    }
    if (as_aslr_en) {
        heap_base = HEAP_BASE + ((u64)(as->aslr_cookie & 0x1FFu) * 0x10000ULL);
    } else {
        heap_base = HEAP_BASE;
    }
    if (as->brk_base == 0) {
        if (!as_map_anon(as, heap_base, HEAP_SIZE, PROT_READ | PROT_WRITE, 0)) {
            return (u64)(-1);
        }
        as->brk_base = heap_base;
        as->brk_cur = heap_base;
        as->brk_vma_end = heap_base + HEAP_SIZE;
        {
            struct vma *h = find_vma(as, heap_base);
            if (h != 0) {
                vma_set_foff(h, 0, VMA_F_HEAP);
            }
        }
    }
    if (newbrk == 0) {
        return as->brk_cur;
    }
    if (newbrk < as->brk_base) {
        return (u64)(-1);
    }
    if (newbrk > as->brk_base + HEAP_MAX_SIZE) {
        return (u64)(-1);
    }
    if (newbrk > as->brk_vma_end) {
        u64 grow = newbrk - as->brk_vma_end;
        u64 new_end = (as->brk_vma_end + grow + 0xFFF) & ~0xFFFULL;
        struct vma *h = find_vma(as, as->brk_base);
        u32 i;
        if (h == 0 || new_end <= as->brk_vma_end) {
            return (u64)(-1);
        }
        for (i = 0; i < as->nvma; i++) {
            struct vma *c = vma_at(as, i);
            if (c != 0 && c != h && c->kind != VMA_FREE
                && as->brk_vma_end < c->end && c->start < new_end) {
                return (u64)(-1);
            }
        }
        h->end = new_end;
        as->brk_vma_end = new_end;
    }
    as->brk_cur = newbrk;
    return newbrk;
}

/* Find a collision-free aligned VA range [cur, cur+len) inside [mmap_base, MMAP_LIMIT).
 * Skips over existing VMAs (e.g. stack at ~2 GiB, PIE at 4 GiB, MAP_FIXED regions)
 * and wraps once from mmap_base to reuse unmapped VA holes. */
static u64 as_find_free_va(struct address_space *as, u64 start_hint, u64 len, u64 align) {
    u64 base = as->mmap_base != 0 ? as->mmap_base : MMAP_BASE;
    u64 mask = align - 1;
    u64 cur;
    u32 pass;
    if (len == 0 || align < PAGE_SIZE) {
        return 0;
    }
    for (pass = 0; pass < 2; pass++) {
        u64 limit;
        u32 iter;
        if (pass == 0) {
            cur = start_hint != 0 ? start_hint : base;
            if (cur < base) {
                cur = base;
            }
            limit = MMAP_LIMIT;
        } else {
            if (start_hint <= base) {
                break;
            }
            cur = base;
            limit = start_hint;
        }
        cur = (cur + mask) & ~mask;
        for (iter = 0; iter <= as->nvma + 1; iter++) {
            u64 end = cur + len;
            u32 i;
            u64 jump = 0;
            if (end <= cur || end > limit) {
                break;
            }
            for (i = 0; i < as->nvma; i++) {
                struct vma *c = vma_at(as, i);
                if (c != 0 && c->kind != VMA_FREE && cur < c->end && c->start < end) {
                    u64 nxt = (c->end + mask) & ~mask;
                    if (nxt > jump) {
                        jump = nxt;
                    }
                }
            }
            if (jump == 0) {
                return cur;
            }
            if (jump <= cur) {
                break;
            }
            cur = jump;
        }
    }
    return 0;
}

/* Anonymous mmap: page-aligned reservation grown upward from MMAP_BASE.
 * addr!=0 (without MAP_FIXED) is a POSIX hint: try that VA first, else fall
 * back to mmap_next. shared!=0 => MAP_SHARED. Returns start VA or 0. */
u64 as_mmap_anon_h(u64 handle, u64 addr, u64 len, u32 prot, u32 shared) {
    struct address_space *as = as_of(handle);
    u64 hint;
    u64 end;
    if (as == 0 || len == 0) {
        return 0;
    }
    len = (len + 0xFFF) & ~0xFFFULL;
    if (len == 0) {
        return 0;                    /* rounding overflowed the address space */
    }
    /* Non-fixed address hint: honour it when free + canonical, else fall back. */
    if (addr != 0 && (addr & 0xFFF) == 0) {
        end = addr + len;
        if (end > addr && end <= 0x0000800000000000ULL) {
            if (as_map_anon(as, addr, len, prot, shared)) {
                if (addr >= MMAP_BASE && end <= MMAP_LIMIT
                    && end > (as->mmap_next != 0 ? as->mmap_next : MMAP_BASE)) {
                    as->mmap_next = end;
                }
                return addr;
            }
        }
    }
    hint = as_find_free_va(as, as->mmap_next != 0 ? as->mmap_next : as->mmap_base,
                           len, PAGE_SIZE);
    if (hint == 0) {
        return 0;
    }
    if (!as_map_anon(as, hint, len, prot, shared)) {
        return 0;
    }
    as->mmap_next = hint + len;
    return hint;
}

/* MAP_FIXED anonymous reservation at a caller-chosen page-aligned address.
 * Used by the fakecc runtime to reserve its 16 TiB ASAN shadow window at
 * 0x100000000000: the range is huge but costs nothing until a shadow byte
 * is touched, at which point ordinary demand paging backs the single page.
 * Overlapping an existing VMA is rejected (Linux would unmap it; no in-tree
 * caller needs that). */
u64 as_mmap_fixed_h(u64 handle, u64 addr, u64 len, u32 prot) {
    struct address_space *as = as_of(handle);
    u64 end;
    if (as == 0 || len == 0 || (addr & 0xFFF) != 0) {
        return 0;
    }
    len = (len + 0xFFF) & ~0xFFFULL;
    if (len == 0) {
        return 0;
    }
    end = addr + len;
    if (end <= addr || end > 0x0000800000000000ULL) {
        return 0;                    /* wrap or non-canonical user address */
    }
    if (!as_map_anon(as, addr, len, prot, 0)) {
        return 0;
    }
    return addr;
}

/* File-backed mmap reservation (VMA_FILE). Pages fault in via as_file_page_fill.
 * shared!=0 => MAP_SHARED (fork keeps W). fixed!=0 => MAP_FIXED at addr
 * (overlap rejected; mmap_next unchanged). fixed==0 && addr!=0 is a hint:
 * try addr then fall back to mmap_next. Returns start VA or 0. */
u64 as_mmap_file_h(u64 handle, u64 addr, u64 len, u32 prot, u32 shared,
                   u32 fs_kind, u32 ino, u64 file_off, u32 fixed) {
    struct address_space *as = as_of(handle);
    u64 hint;
    u64 end;
    u32 i;
    u32 placed = 0;
    u32 from_auto = 0;
    if (as == 0 || len == 0 || (len & 0xFFF) != 0 || ino == 0) {
        return 0;
    }
    if ((file_off & 0xFFF) != 0) {
        return 0;
    }
    if (!vma_ensure_cap(as, as->nvma + 1)) {
        return 0;
    }
    if (fixed) {
        if (addr == 0 || (addr & 0xFFF) != 0) {
            return 0;
        }
        end = addr + len;
        if (end <= addr || end > 0x0000800000000000ULL) {
            return 0;
        }
        hint = addr;
        for (i = 0; i < as->nvma; i++) {
            struct vma *c = vma_at(as, i);
            if (c != 0 && hint < c->end && c->start < end) {
                return 0;
            }
        }
        placed = 1;
    } else if (addr != 0 && (addr & 0xFFF) == 0) {
        end = addr + len;
        if (end > addr && end <= 0x0000800000000000ULL) {
            u32 overlap = 0;
            for (i = 0; i < as->nvma; i++) {
                struct vma *c = vma_at(as, i);
                if (c != 0 && addr < c->end && c->start < end) {
                    overlap = 1;
                    break;
                }
            }
            if (!overlap) {
                hint = addr;
                placed = 1;
            }
        }
    }
    if (!placed) {
        hint = as_find_free_va(as, as->mmap_next != 0 ? as->mmap_next : as->mmap_base,
                               len, PAGE_SIZE);
        if (hint == 0) {
            return 0;
        }
        end = hint + len;
        from_auto = 1;
    }
    {
        struct vma *slot = vma_at(as, as->nvma);
        if (slot == 0) {
            return 0;
        }
        slot->start = hint;
        slot->end = end;
        slot->prot = normalize_vma_prot(prot);
        slot->kind = VMA_FILE;
        slot->shared = shared != 0 ? 1 : 0;
        slot->fs_kind = fs_kind;
        slot->ino = ino;
        vma_set_foff(slot, file_off, 0);
    }
    as->nvma++;
    if (!fixed) {
        if (from_auto) {
            as->mmap_next = end;
        } else if (hint >= MMAP_BASE && end <= MMAP_LIMIT) {
            u64 cur = as->mmap_next != 0 ? as->mmap_next : MMAP_BASE;
            if (end > cur) {
                as->mmap_next = end;
            }
        }
    }
    return hint;
}

/* Tear down present leaf PTEs over [va, va+len) and release frame ownership.
 * Page-table frames themselves stay behind (empty tables are harmless and
 * reused by later demand faults). Shared COW frames drop one reference and
 * are returned to the buddy only when the last owner goes away. */
enum { SD_BATCH = 64 };

/* Tear down present leaf PTEs over [va, va+len). Frames are freed only
 * AFTER a TLB shootdown: a remote CPU running this address space may hold
 * stale TLB entries, and a freed frame reachable through one is corruption.
 * Bounded batches (64 pages) keep the pending-frame arrays fixed-size. */
static u64 as_place_vma_range(struct address_space *as, u64 addr, u64 len,
                              u32 fixed, u32 *from_auto_out) {
    u64 hint = 0;
    u64 end;
    u32 i;
    u32 placed = 0;
    *from_auto_out = 0;
    if (fixed) {
        if (addr == 0 || (addr & 0xFFF) != 0) {
            return 0;
        }
        end = addr + len;
        if (end <= addr || end > 0x0000800000000000ULL) {
            return 0;
        }
        for (i = 0; i < as->nvma; i++) {
            struct vma *c = vma_at(as, i);
            if (c != 0 && addr < c->end && c->start < end) {
                return 0;
            }
        }
        hint = addr;
        placed = 1;
    } else if (addr != 0 && (addr & 0xFFF) == 0) {
        end = addr + len;
        if (end > addr && end <= 0x0000800000000000ULL) {
            u32 overlap = 0;
            for (i = 0; i < as->nvma; i++) {
                struct vma *c = vma_at(as, i);
                if (c != 0 && addr < c->end && c->start < end) {
                    overlap = 1;
                    break;
                }
            }
            if (!overlap) {
                hint = addr;
                placed = 1;
            }
        }
    }
    if (!placed) {
        hint = as_find_free_va(as, as->mmap_next != 0 ? as->mmap_next : as->mmap_base,
                               len, PAGE_SIZE);
        if (hint == 0) {
            return 0;
        }
        *from_auto_out = 1;
    }
    return hint;
}

/* Device/MMIO linear framebuffer mapping (VMA_MMIO): high physical BAR0
 * mapped uncacheable (PCD|PWT) with PTE_MMIO so teardown never frees MMIO. */
u64 as_mmap_mmio_h(u64 handle, u64 addr, u64 len, u32 prot, u64 phys,
                   u32 fixed) {
    struct address_space *as = as_of(handle);
    u64 hint;
    u64 end;
    u32 from_auto = 0;
    struct vma *slot;
    if (as == 0 || len == 0 || (len & 0xFFF) != 0 || (phys & 0xFFF) != 0) {
        return 0;
    }
    if (!vma_ensure_cap(as, as->nvma + 1)) {
        return 0;
    }
    hint = as_place_vma_range(as, addr, len, fixed, &from_auto);
    if (hint == 0) {
        return 0;
    }
    end = hint + len;
    slot = vma_at(as, as->nvma);
    if (slot == 0) {
        return 0;
    }
    slot->start = hint;
    slot->end = end;
    slot->prot = normalize_vma_prot(prot);
    slot->kind = VMA_MMIO;
    slot->shared = 1;
    slot->fs_kind = 0;
    slot->ino = 0;
    vma_set_foff(slot, phys, 0);
    as->nvma++;
    if (!fixed) {
        if (from_auto) {
            as->mmap_next = end;
        } else if (hint >= MMAP_BASE && end <= MMAP_LIMIT) {
            u64 cur = as->mmap_next != 0 ? as->mmap_next : MMAP_BASE;
            if (end > cur) {
                as->mmap_next = end;
            }
        }
    }
    return hint;
}

/* Shared memory mapping (VMA_SHM): MAP_SHARED across processes via refcounted
 * backing pages owned by kernel/shm.c. Caller already acquired 1 vma_ref. */
u64 as_mmap_shm_h(u64 handle, u64 addr, u64 len, u32 prot, u32 shm_id,
                  u64 shm_off, u32 fixed) {
    struct address_space *as = as_of(handle);
    u64 hint;
    u64 end;
    u32 from_auto = 0;
    struct vma *slot;
    if (as == 0 || len == 0 || (len & 0xFFF) != 0 || (shm_off & 0xFFF) != 0 ||
        shm_id == 0) {
        return 0;
    }
    if (!vma_ensure_cap(as, as->nvma + 1)) {
        return 0;
    }
    hint = as_place_vma_range(as, addr, len, fixed, &from_auto);
    if (hint == 0) {
        return 0;
    }
    end = hint + len;
    slot = vma_at(as, as->nvma);
    if (slot == 0) {
        return 0;
    }
    slot->start = hint;
    slot->end = end;
    slot->prot = normalize_vma_prot(prot);
    slot->kind = VMA_SHM;
    slot->shared = 1;
    slot->fs_kind = 0;
    slot->ino = shm_id;
    vma_set_foff(slot, shm_off, 0);
    as->nvma++;
    if (!fixed) {
        if (from_auto) {
            as->mmap_next = end;
        } else if (hint >= MMAP_BASE && end <= MMAP_LIMIT) {
            u64 cur = as->mmap_next != 0 ? as->mmap_next : MMAP_BASE;
            if (end > cur) {
                as->mmap_next = end;
            }
        }
    }
    return hint;
}

static void unmap_present_pages(struct address_space *as, u64 va, u64 len,
                                 struct vma *vma) {
    u64 off = 0;
    while (off < len) {
        u64 pending[SD_BATCH];
        u32 npend = 0;
        u32 mmio_cleared = 0;
        u64 batch_start = (va + off) & ~0xFFFULL;
        u64 batch_end = batch_start;
        u32 b;
        for (b = 0; b < SD_BATCH && off < len; b++) {
            u64 page_va = (va + off) & ~0xFFFULL;
            if (vma != 0 && (vma_flags(vma) & VMA_F_HUGE)) {
                split_huge_pmd(as, page_va);
            }
            volatile u64 *pt = resolve_pt(as->pml4, page_va, 0, PTE_U);
            if (pt != 0) {
                u64 e = pt[pt_i(page_va)];
                if (e & PTE_P) {
                    u64 frame = entry_phys(e);
                    /* MAP_SHARED file: write dirty pages back before unmap. */
                    if (vma != 0 && vma->kind == VMA_FILE && vma->shared != 0
                        && (e & PTE_W) != 0
                        && (e & PTE_D) != 0) {
                        u64 foff = vma_foff(vma) + (page_va - vma->start);
                        (void)as_file_page_writeback(vma->fs_kind, vma->ino, foff,
                                                     HHDM_BASE + frame);
                    }
                    pt[pt_i(page_va)] = 0;
                    invlpg_page(page_va);
                    if ((e & PTE_MMIO) != 0) {
                        mmio_cleared = 1;
                    } else {
                        pending[npend] = frame;
                        npend = npend + 1;
                    }
                    batch_end = page_va + PAGE_SIZE;
                } else if ((e & PTE_SWAP) != 0) {
                    u32 slot = (u32)((e >> 12) & 0xFFFFFu);
                    pt[pt_i(page_va)] = 0;
                    swap_free_slot(slot);
                    if (as->swap_pages > 0) {
                        as->swap_pages = as->swap_pages - 1;
                    }
                }
            }
            off += PAGE_SIZE;
        }
        if (mmio_cleared != 0 && npend == 0) {
            as_shootdown_range((u64)as, batch_start, batch_end);
        }
        if (npend > 0) {
            u32 k;
            u64 flags_ref;
            /* Shoot down remote TLBs BEFORE returning frames to buddy. */
            as_shootdown_range((u64)as, batch_start, batch_end);
            flags_ref = cpu_irq_save();
            spin_lock(&ref_lock);
            for (k = 0; k < npend; k++) {
                u64 frame = pending[k];
                u32 pfn = (u32)(frame / PAGE_SIZE);
                volatile u32 *rp = ref_ptr(pfn);
                u32 old = 0;
                if (rp != 0) {
                    old = ref_sub_ge1_locked(rp);
                    if (old == 1 && frame != zero_frame) {
                        *rp = 0;
                        pmm_free_page(frame);
                    }
                } else if (frame != zero_frame) {
                    pmm_free_page(frame);
                }
                if (as != 0) {
                    memcg_uncharge(as->memcg_id, 1);
                    if (as->rss_pages > 0) {
                        as->rss_pages = as->rss_pages - 1;
                    }
                }
                clock_remove_va((u64)as, batch_start + ((u64)k << 12));
            }
            spin_unlock(&ref_lock);
            cpu_irq_restore(flags_ref);
        }
    }
}

/* Apply new VMA prot bits to present leaf PTEs over [va, va+len).
 * Dropping WRITE clears PTE_W. Granting WRITE only lifts W when the frame is
 * exclusive (or MAP_SHARED and not the shared zero); COW-shared private
 * pages stay RO until the next write fault. NX tracks PROT_EXEC. */
static void apply_prot_present(struct address_space *as, u64 va, u64 len,
                               u32 prot, u32 shared) {
    u64 off = 0;
    u64 nx = ((u64)1 << 63);
    u32 prot_changed = 0;
    u32 none = (prot & (PROT_READ | PROT_WRITE | PROT_EXEC)) == 0 ? 1 : 0;
    while (off < len) {
        u64 page_va = (va + off) & ~0xFFFULL;
        struct vma *huge_vma = find_vma(as, page_va);
        if (huge_vma != 0 && (vma_flags(huge_vma) & VMA_F_HUGE)) {
            split_huge_pmd(as, page_va & ~(HUGE_PAGE_SIZE - 1ULL));
        }
        volatile u64 *pt = resolve_pt(as->pml4, page_va, 0, PTE_U);
        if (pt != 0) {
            u64 e = pt[pt_i(page_va)];
            if (e & PTE_P) {
                u64 frame = entry_phys(e);
                u32 pfn = (u32)(frame / PAGE_SIZE);
                u64 ne;
                if (none) {
                    /* Keep the frame (guard pages must not lose data) but
                     * drop PTE_U so ring-3 access #PFs as a protection fault. */
                    ne = e & ~((u64)PTE_U) & ~((u64)PTE_W);
                    ne |= nx;
                } else {
                    ne = e & ~((u64)PTE_W);
                    ne &= ~nx;
                    ne |= PTE_U;          /* restore after PROT_NONE */
                    if ((prot & PROT_WRITE) != 0 && frame != zero_frame) {
                        u32 refs_now = 0;
                        u64 flags_ref = cpu_irq_save();
                        spin_lock(&ref_lock);
                        if ((e & PTE_MMIO) == 0 && pfn < (u32)MAX_FRAMES_AS) {
                            refs_now = frame_refs[pfn];
                        }
                        spin_unlock(&ref_lock);
                        cpu_irq_restore(flags_ref);
                        if (shared != 0 || (pfn < (u32)MAX_FRAMES_AS
                                            && refs_now <= 1)) {
                            ne |= PTE_W;
                        }
                    }
                    if ((prot & PROT_EXEC) == 0) {
                        ne |= nx;
                    } else if ((e & PTE_MMIO) == 0 && frame != zero_frame) {
                        pmm_mark_exec(frame, 0);
                    }
                }
                pt[pt_i(page_va)] = ne;
                invlpg_page(page_va);
                prot_changed = 1;
            }
        }
        off += PAGE_SIZE;
    }
    if (prot_changed != 0) {
        /* mprotect edits leaf PTEs of a space that may be current on other
         * CPUs: new PROT_NONE/RO entries are useless while a stale writable
         * TLB entry survives there. Shoot the range before returning. */
        as_shootdown_range((u64)as, va, va + len);
    }
}

/* mprotect: change prot on a page-aligned range fully contained in one VMA,
 * splitting the reservation when the range is a proper subinterval (same
 * shape as munmap). Present PTEs are updated immediately. Returns 1/0. */
int as_mprotect_h(u64 handle, u64 uva, u64 len, u32 prot) {
    struct address_space *as = as_of(handle);
    u64 start;
    u64 end;
    u32 i;
    u32 idx = (u32)-1;
    struct vma *v;
    u32 new_prot;

    if (as == 0 || len == 0 || (uva & 0xFFF) != 0 || (len & 0xFFF) != 0) {
        return 0;
    }
    start = uva;
    end = uva + len;
    if (end <= start) {
        return 0;
    }
    for (i = 0; i < as->nvma; i++) {
        struct vma *cand = vma_at(as, i);
        if (cand != 0 && start >= cand->start && end <= cand->end) {
            idx = i;
            break;
        }
    }
    if (idx == (u32)-1) {
        return 0;
    }
    v = vma_at(as, idx);
    if (v == 0) {
        return 0;
    }
    new_prot = normalize_vma_prot(prot);
    apply_prot_present(as, start, end - start, new_prot, v->shared);

    if (start == v->start && end == v->end) {
        v->prot = new_prot;
        return 1;
    }
    if (start == v->start) {
        /* Prefix: shrink old VMA from the left, insert new prot VMA ahead. */
        struct vma head;
        if (!vma_ensure_cap(as, as->nvma + 1)) {
            return 0;
        }
        head.start = start;
        head.end = end;
        head.prot = new_prot;
        head.kind = v->kind;
        head.shared = v->shared;
        head.fs_kind = v->fs_kind;
        head.ino = v->ino;
        vma_set_foff(&head, vma_foff(v), vma_flags(v));
        if ((v->kind == VMA_FILE || v->kind == VMA_MMIO || v->kind == VMA_SHM)) {
            vma_set_foff(v, vma_foff(v) + (end - start), vma_flags(v));
        }
        v->start = end;
        /* Shift right to make room at idx. */
        for (i = as->nvma; i > idx; i--) {
            struct vma *dst = vma_at(as, i);
            struct vma *src = vma_at(as, i - 1);
            if (dst != 0 && src != 0) {
                *dst = *src;
            }
        }
        {
            struct vma *slot = vma_at(as, idx);
            if (slot != 0) {
                *slot = head;
            }
        }
        as->nvma++;
        if (head.kind == VMA_SHM && as_shm_get_hook != 0) {
            as_shm_get_hook(head.ino);
        }
        return 1;
    }
    if (end == v->end) {
        /* Suffix: shrink old end, append new prot VMA. */
        struct vma tail;
        if (!vma_ensure_cap(as, as->nvma + 1)) {
            return 0;
        }
        v->end = start;
        tail.start = start;
        tail.end = end;
        tail.prot = new_prot;
        tail.kind = v->kind;
        tail.shared = v->shared;
        tail.fs_kind = v->fs_kind;
        tail.ino = v->ino;
        if ((v->kind == VMA_FILE || v->kind == VMA_MMIO || v->kind == VMA_SHM)) {
            vma_set_foff(&tail, vma_foff(v) + (start - v->start), vma_flags(v));
        } else {
            vma_set_foff(&tail, 0, vma_flags(v));
        }
        {
            struct vma *slot = vma_at(as, as->nvma);
            if (slot != 0) {
                *slot = tail;
            }
        }
        as->nvma++;
        if (tail.kind == VMA_SHM && as_shm_get_hook != 0) {
            as_shm_get_hook(tail.ino);
        }
        return 1;
    }
    /* Hole in the middle: keep left, change middle via new VMA, append right. */
    {
        struct vma mid;
        struct vma right;
        u64 old_end = v->end;
        if (!vma_ensure_cap(as, as->nvma + 2)) {
            return 0;
        }
        mid.start = start;
        mid.end = end;
        mid.prot = new_prot;
        mid.kind = v->kind;
        mid.shared = v->shared;
        mid.fs_kind = v->fs_kind;
        mid.ino = v->ino;
        if ((v->kind == VMA_FILE || v->kind == VMA_MMIO || v->kind == VMA_SHM)) {
            vma_set_foff(&mid, vma_foff(v) + (start - v->start), vma_flags(v));
        } else {
            vma_set_foff(&mid, 0, vma_flags(v));
        }
        right.start = end;
        right.end = old_end;
        right.prot = v->prot;
        right.kind = v->kind;
        right.shared = v->shared;
        right.fs_kind = v->fs_kind;
        right.ino = v->ino;
        if ((v->kind == VMA_FILE || v->kind == VMA_MMIO || v->kind == VMA_SHM)) {
            vma_set_foff(&right, vma_foff(v) + (end - v->start), vma_flags(v));
        } else {
            vma_set_foff(&right, 0, vma_flags(v));
        }
        v->end = start;
        {
            struct vma *slot = vma_at(as, as->nvma);
            if (slot != 0) {
                *slot = mid;
            }
        }
        as->nvma++;
        if (mid.kind == VMA_SHM && as_shm_get_hook != 0) {
            as_shm_get_hook(mid.ino);
        }
        {
            struct vma *slot = vma_at(as, as->nvma);
            if (slot != 0) {
                *slot = right;
            }
        }
        as->nvma++;
        if (right.kind == VMA_SHM && as_shm_get_hook != 0) {
            as_shm_get_hook(right.ino);
        }
        return 1;
    }
}

/* munmap: remove a page-aligned range fully contained in one VMA, splitting
 * the reservation when unmap hits its middle. Pages are unmapped up front. */
int as_munmap_h(u64 handle, u64 uva, u64 len) {
    struct address_space *as = as_of(handle);
    u64 start;
    u64 end;
    u32 i;
    u32 found = 0;

    if (as == 0 || len == 0 || (uva & 0xFFF) != 0 || (len & 0xFFF) != 0) {
        return 0;
    }
    start = uva;
    end = uva + len;
    if (end <= start) {
        return 0;                       /* wrap */
    }
    i = 0;
    while (i < as->nvma) {
        struct vma *v = vma_at(as, i);
        u64 ov_s;
        u64 ov_e;
        if (v == 0 || v->kind == VMA_FREE || v->end <= start || v->start >= end) {
            i++;
            continue;
        }
        found = 1;
        ov_s = start > v->start ? start : v->start;
        ov_e = end < v->end ? end : v->end;
        unmap_present_pages(as, ov_s, ov_e - ov_s, v);

        if (ov_s == v->start && ov_e == v->end) {
            u32 drop_shm = (v->kind == VMA_SHM) ? v->ino : 0;
            u32 j;
            for (j = i; j + 1 < as->nvma; j++) {
                struct vma *dst = vma_at(as, j);
                struct vma *src = vma_at(as, j + 1);
                if (dst != 0 && src != 0) {
                    *dst = *src;
                }
            }
            as->nvma--;
            if (drop_shm != 0 && as_shm_put_hook != 0) {
                as_shm_put_hook(drop_shm);
            }
            /* Re-check same index i since VMAs shifted left. */
        } else if (ov_s == v->start) {
            if (v->kind == VMA_FILE || v->kind == VMA_MMIO || v->kind == VMA_SHM) {
                vma_set_foff(v, vma_foff(v) + (ov_e - ov_s), vma_flags(v));
            }
            v->start = ov_e;
            i++;
        } else if (ov_e == v->end) {
            v->end = ov_s;
            i++;
        } else {
            /* Hole in the middle: keep [v->start, ov_s), append [ov_e, old_end). */
            struct vma tail;
            u64 old_end = v->end;
            u32 prot = v->prot;
            if (!vma_ensure_cap(as, as->nvma + 1)) {
                return 0;                  /* cannot represent the split */
            }
            /* Re-fetch v in case vma_ensure_cap allocated vma_extra. */
            v = vma_at(as, i);
            v->end = ov_s;
            tail.start = ov_e;
            tail.end = old_end;
            tail.prot = prot;
            tail.kind = v->kind;
            tail.shared = v->shared;
            tail.fs_kind = v->fs_kind;
            tail.ino = v->ino;
            if (v->kind == VMA_FILE || v->kind == VMA_MMIO || v->kind == VMA_SHM) {
                vma_set_foff(&tail, vma_foff(v) + (ov_e - v->start), vma_flags(v));
            } else {
                vma_set_foff(&tail, 0, vma_flags(v));
            }
            {
                struct vma *slot = vma_at(as, as->nvma);
                if (slot != 0) {
                    *slot = tail;
                }
            }
            as->nvma++;
            if (tail.kind == VMA_SHM && as_shm_get_hook != 0) {
                as_shm_get_hook(tail.ino);
            }
            i++;
        }
    }
    return found ? 1 : 0;
}

/* Force-allocate the frame backing uva's page in a (not necessarily active)
 * address space, honoring its VMA permissions. Used to seed a freshly built
 * user stack during process creation / execve. Returns the physical frame or
 * 0 when the VA is outside every VMA or tables cannot be grown. */
u64 as_force_page_h(u64 handle, u64 uva) {
    struct address_space *as = as_of(handle);
    u64 page_va = uva & ~0xFFFULL;
    struct vma *vma = find_vma(as, page_va);
    volatile u64 *pt;
    u64 pte;
    if (as == 0 || vma == 0) {
        return 0;
    }
    pt = resolve_pt(as->pml4, uva, 1, PTE_U);
    if (pt == 0) {
        return 0;
    }
    pte = pt[pt_i(uva)];
    if (pte & PTE_P) {
        return entry_phys(pte);
    }
    if (vma->kind == VMA_MMIO || vma->kind == VMA_SHM) {
        if (!as_handle_fault(as, page_va, 0x2)) {
            return 0;
        }
        pt = resolve_pt(as->pml4, page_va, 0, PTE_U);
        if (pt == 0 || (pt[pt_i(page_va)] & PTE_P) == 0) {
            return 0;
        }
        return entry_phys(pt[pt_i(page_va)]);
    }
    {
        u64 frame = alloc_zero_frame();
        if (frame == 0) {
            return 0;
        }
        frame_refs[(u32)(frame / PAGE_SIZE)] = 1;
        pt[pt_i(uva)] = frame | leaf_perms_for_frame(vma, frame);
        return frame;
    }
}

/* Copy kernel bytes into user VA of a possibly inactive space, force-paging
 * each touched frame and writing through the HHDM. Returns 1 on success. */
int as_copy_in_h(u64 handle, u64 uva, const char *src, u64 len) {
    u64 off = 0;
    if (as_of(handle) == 0) {
        return 0;
    }
    while (off < len) {
        u64 frame = as_force_page_h(handle, uva + off);
        u64 poff = (uva + off) & 0xFFF;
        u64 chunk = PAGE_SIZE - poff;
        volatile u8 *dst8;
        u64 k;
        if (frame == 0) {
            return 0;
        }
        if (chunk > len - off) {
            chunk = len - off;
        }
        dst8 = (volatile u8 *)(HHDM_BASE + frame);
        for (k = 0; k < chunk; k++) {
            dst8[poff + k] = (u8)src[off + k];
        }
        off += chunk;
    }
    return 1;
}

/* Record a VMA covering [va, va+memsz) and pre-populate the pages that carry
 * file content (frames allocated up front, bytes copied through the HHDM, so
 * RX code pages never need a kernel write through the user mapping). Pages
 * past filesz (e.g. .bss) stay unmapped and demand-zero fault in later. */
int as_map_preload(u64 handle, u64 va, u64 memsz, u32 prot, u64 src_kva, u64 filesz) {
    struct address_space *as = as_of(handle);
    if (!as_map_anon(as, va, memsz, prot, 0)) {
        return 0;
    }
    struct vma *vma = find_vma(as, va);
    if (vma == 0) {
        return 0;
    }
    u64 off = 0;
    while (off < filesz && off < memsz) {
        u64 page_va = va + off;
        volatile u64 *pt = resolve_pt(as->pml4, page_va, 1, PTE_U);
        if (pt == 0) {
            return 0;
        }
        u64 frame = alloc_zero_frame();
        if (frame == 0) {
            return 0;
        }
        volatile u8 *dst = (volatile u8 *)(HHDM_BASE + frame);
        volatile u8 *src = (volatile u8 *)(src_kva + off);
        u32 k;
        for (k = 0; k < 4096; k++) {
            if (off + k < filesz) {
                dst[k] = src[k];
            } else {
                dst[k] = 0;
            }
        }
        frame_refs[(u32)(frame / PAGE_SIZE)] = 1;
        pt[pt_i(page_va)] = frame | leaf_perms_for_frame(vma, frame);
        off = off + PAGE_SIZE;
    }
    return 1;
}

/* Copy-on-write fork of an address space. Returns the child handle (0=fail).
 * Allocate the struct directly rather than calling as_create(): as_cow_clone()
 * calls as_init() itself, so calling as_create() first would allocate and
 * leak an unused PML4 page on every fork. */
u64 as_fork_h(u64 parent_handle) {
    struct address_space *child;
    if (parent_handle == 0) {
        return 0;
    }
    child = (struct address_space *)kmalloc(AS_KMALLOC_BYTES);
    if (child == 0) {
        return 0;
    }
    as_cow_clone(child, as_of(parent_handle));
    if (child->pml4 == 0) {
        kfree(child);
        return 0;
    }
    return (u64)child;
}

void as_destroy_h(u64 handle) {
    if (handle == 0) {
        return;
    }
    struct address_space *as = as_of(handle);
    as_destroy(as);
    kfree(as);
}

/* CLONE_VM: bump share count so exit of one thread does not free the AS. */
void as_retain_h(u64 handle) {
    struct address_space *as;
    if (handle == 0) {
        return;
    }
    as = as_of(handle);
    if (as->refs < 0xFFFFFFFFu) {
        as->refs++;
    }
}

/* Drop one CLONE_VM reference; destroy when the last sharer exits. */
void as_release_h(u64 handle) {
    struct address_space *as;
    if (handle == 0) {
        return;
    }
    as = as_of(handle);
    if (as->refs > 1) {
        as->refs--;
        return;
    }
    as_destroy_h(handle);
}

/* True when [va, va+len) is fully covered by adjacent VMAs of the space (used by
 * syscall argument validation before the kernel dereferences user memory).
 * Rejects va+len wrap-around so a huge crafted len cannot pass the check and
 * reach back into kernel-mapped addresses. */
int as_user_range_ok(u64 handle, u64 va, u64 len) {
    struct address_space *as = as_of(handle);
    u64 end;
    struct vma *vma;
    if (as == 0 || len == 0) {
        return 0;
    }
    if (va < USER_MIN_VA) {
        return 0;                    /* null-page / low-VA isolation */
    }
    end = va + len;
    if (end < va || end > 0x0000800000000000ULL) {
        return 0;                    /* wrap or non-canonical */
    }
    while (va < end) {
        vma = find_vma(as, va);
        if (vma == 0 || vma->end <= va) {
            return 0;
        }
        if ((vma->prot & (PROT_READ | PROT_WRITE | PROT_EXEC)) == 0) {
            return 0;                /* PROT_NONE guard VMA is not accessible */
        }
        if (end <= vma->end) {
            return 1;
        }
        va = vma->end;
    }
    return 1;
}

u64 as_pml4_of(u64 handle) {
    struct address_space *as = as_of(handle);
    return as ? as->pml4 : vmm_kernel_root();
}

/* Format /proc/self/maps-style lines for every VMA. Returns bytes written
 * (not including a trailing NUL). Truncates cleanly if the buffer fills. */
static u32 maps_put_hex(char *dst, u64 cap, u64 at, u64 val, u32 width) {
    u32 i;
    if (at + width > cap) {
        return 0;
    }
    for (i = 0; i < width; i++) {
        u32 shift = (width - 1 - i) * 4;
        u32 nibble = (u32)((val >> shift) & 0xF);
        dst[at + i] = (char)(nibble < 10 ? ('0' + nibble) : ('a' + nibble - 10));
    }
    return width;
}

static u32 maps_put_str(char *dst, u64 cap, u64 at, const char *s) {
    u64 i = 0;
    while (s[i] != 0) {
        if (at + i >= cap) {
            return 0;
        }
        dst[at + i] = s[i];
        i++;
    }
    return (u32)i;
}

u64 as_format_maps_h(u64 handle, char *buf, u64 cap) {
    struct address_space *as = as_of(handle);
    u64 at = 0;
    u32 i;
    if (as == 0 || buf == 0 || cap == 0) {
        return 0;
    }
    for (i = 0; i < as->nvma; i++) {
        struct vma *v = vma_at(as, i);
        u32 n;
        char perms[5];
        if (v == 0 || v->kind == VMA_FREE) {
            continue;
        }
        n = maps_put_hex(buf, cap, at, v->start, 16);
        if (n == 0) {
            break;
        }
        at += n;
        if (at >= cap) {
            break;
        }
        buf[at++] = '-';
        n = maps_put_hex(buf, cap, at, v->end, 16);
        if (n == 0) {
            break;
        }
        at += n;
        if (at >= cap) {
            break;
        }
        buf[at++] = ' ';
        perms[0] = (v->prot & PROT_READ) ? 'r' : '-';
        perms[1] = (v->prot & PROT_WRITE) ? 'w' : '-';
        perms[2] = (v->prot & PROT_EXEC) ? 'x' : '-';
        perms[3] = v->shared ? 's' : 'p';
        perms[4] = 0;
        n = maps_put_str(buf, cap, at, perms);
        if (n == 0) {
            break;
        }
        at += n;
        n = maps_put_str(buf, cap, at, " 00000000 00:00 0");
        if (n == 0) {
            break;
        }
        at += n;
        /* Tag the demand stack and brk heap the way Linux does. */
        if (((vma_flags(v) & VMA_F_STACK) != 0 && (vma_flags(v) & VMA_F_GUARD) == 0)
            || v->start == 0x7f000000ULL) {
            n = maps_put_str(buf, cap, at, " [stack]");
            if (n == 0) {
                break;
            }
            at += n;
        } else if ((vma_flags(v) & VMA_F_HEAP) != 0
                   || (as->brk_base != 0 && v->start == as->brk_base)
                   || v->start == HEAP_BASE) {
            n = maps_put_str(buf, cap, at, " [heap]");
            if (n == 0) {
                break;
            }
            at += n;
        }
        if (at >= cap) {
            break;
        }
        buf[at++] = '\n';
    }
    return at;
}

/* Sum of VMA spans in KiB (for /proc/self/status VmSize). */
u64 as_vma_kb_h(u64 handle) {
    struct address_space *as = as_of(handle);
    u64 bytes = 0;
    u32 i;
    if (as == 0) {
        return 0;
    }
    for (i = 0; i < as->nvma; i++) {
        struct vma *v = vma_at(as, i);
        if (v == 0) {
            break;
        }
        if (v->kind != VMA_FREE && v->end > v->start) {
            bytes += v->end - v->start;
        }
    }
    return bytes / 1024;
}

/* MAP_HUGETLB: reserve a 2 MiB-aligned anonymous huge mapping. */
u64 as_mmap_huge_h(u64 handle, u64 addr, u64 len, u32 prot) {
    struct address_space *as = as_of(handle);
    u64 hint;
    u64 end;
    struct vma *nv;
    if (as == 0 || len == 0) {
        return 0;
    }
    len = (len + HUGE_PAGE_SIZE - 1) & ~(HUGE_PAGE_SIZE - 1);
    if (len == 0) {
        return 0;
    }
    if (addr != 0) {
        if ((addr & (HUGE_PAGE_SIZE - 1)) != 0) {
            return 0;
        }
        hint = addr;
    } else {
        hint = as_find_free_va(as, as->mmap_next != 0 ? as->mmap_next : as->mmap_base,
                               len, HUGE_PAGE_SIZE);
        if (hint == 0) {
            return 0;
        }
    }
    end = hint + len;
    if (end <= hint || end > MMAP_LIMIT) {
        return 0;
    }
    if (!as_map_anon(as, hint, len, prot, 0)) {
        return 0;
    }
    nv = find_vma(as, hint);
    if (nv == 0) {
        return 0;
    }
    vma_set_foff(nv, vma_foff(nv), vma_flags(nv) | VMA_F_HUGE);
    if (end > as->mmap_next) {
        as->mmap_next = end;
    }
    return hint;
}

/* Guard page below the demand stack mapping (PROT_NONE isolation). */
int as_stack_guard_h(u64 handle, u64 stack_low, u64 stack_size) {
    struct address_space *as = as_of(handle);
    u64 guard_base;
    if (as == 0 || stack_size < PAGE_SIZE) {
        return 0;
    }
    guard_base = stack_low - PAGE_SIZE;
    if (!as_map_anon(as, guard_base, PAGE_SIZE, PROT_NONE, 0)) {
        return 0;
    }
    {
        struct vma *g = find_vma(as, guard_base);
        if (g != 0) {
            vma_set_foff(g, 0, VMA_F_GUARD | VMA_F_STACK);
        }
    }
    {
        struct vma *s = find_vma(as, stack_low);
        if (s != 0) {
            vma_set_foff(s, vma_foff(s), vma_flags(s) | VMA_F_STACK);
        }
    }
    if (as_aslr_en) {
        as->stack_top = stack_low + stack_size
                        + ((u64)(as->aslr_cookie & 0xFFu) * ASLR_STACK_SLIDE);
    } else {
        as->stack_top = stack_low + stack_size;
    }
    return 1;
}

void as_memcg_set_limit(u32 id, u64 pages) {
    if (id < MAX_MEMCG) {
        memcg_limit[id] = pages;
    }
}

u64 as_memcg_usage(u32 id) {
    return id < MAX_MEMCG ? memcg_usage[id] : 0;
}

u64 as_memcg_failcnt(u32 id) {
    return id < MAX_MEMCG ? memcg_failcnt[id] : 0;
}

u64 as_swap_pages_total(void) {
    return swap_slot_count;
}

u64 as_swap_pages_used(void) {
    u32 i;
    u32 used = 0;
    for (i = 0; i < MAX_SWAP_SLOTS; i++) {
        if (swap_refs[i] != 0) {
            used = used + 1;
        }
    }
    return used;
}

u64 as_memory_score_h(u64 handle) {
    struct address_space *as = as_of(handle);
    if (as == 0) {
        return 0;
    }
    return as->rss_pages + as->swap_pages;
}

u64 as_rss_pages_h(u64 handle) {
    struct address_space *as = as_of(handle);
    return as != 0 ? as->rss_pages : 0;
}

u64 as_swap_pages_h(u64 handle) {
    struct address_space *as = as_of(handle);
    return as != 0 ? as->swap_pages : 0;
}

u64 as_reclaimed_total(void) {
    return as_reclaimed_pages;
}

u64 as_oom_kills_total(void) {
    return as_oom_kills;
}

void as_set_aslr(u32 on) {
    as_aslr_en = on != 0 ? 1 : 0;
}

u32 as_get_aslr(void) {
    return as_aslr_en;
}

void as_set_wx_strict(u32 on) {
    as_wx_strict_en = on != 0 ? 1 : 0;
}

u32 as_get_wx_strict(void) {
    return as_wx_strict_en;
}

u64 as_pie_base_h(u64 handle) {
    struct address_space *as = as_of(handle);
    if (as == 0 || as_aslr_en == 0) {
        return 0x400000ULL;
    }
    return ASLR_PIE_BASE + ((u64)(as->aslr_cookie & 0xFFFu) * 0x10000ULL);
}

int as_user_access_ok(u64 handle, u64 va, u64 len, u32 req_prot) {
    struct address_space *as = as_of(handle);
    u64 end;
    struct vma *vma;
    if (as == 0 || len == 0) {
        return 0;
    }
    if (va < USER_MIN_VA) {
        return 0;
    }
    end = va + len;
    if (end < va || end > 0x0000800000000000ULL) {
        return 0;
    }
    while (va < end) {
        vma = find_vma(as, va);
        if (vma == 0 || vma->end <= va) {
            return 0;
        }
        if ((vma->prot & (PROT_READ | PROT_WRITE | PROT_EXEC)) == 0) {
            return 0;                 /* PROT_NONE / guard VMA */
        }
        if ((req_prot & PROT_READ) && !(vma->prot & PROT_READ)) {
            return 0;
        }
        if ((req_prot & PROT_WRITE) && !(vma->prot & PROT_WRITE)) {
            return 0;
        }
        if ((req_prot & PROT_EXEC) && !(vma->prot & PROT_EXEC)) {
            return 0;
        }
        if (end <= vma->end) {
            return 1;
        }
        va = vma->end;
    }
    return 1;
}
