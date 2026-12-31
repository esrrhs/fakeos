package kernel;
import mem;
import types;

typedef types.uint8_t  u8;
typedef types.uint32_t u32;
typedef types.uint64_t u64;
typedef types.int64_t  i64;

/* ---------------------------------------------------------------------------
 * Inter-process Shared Memory (/dev/shm/<name>) + MAP_SHARED VMA backing.
 *
 * Each shm object holds an array of up to 512 physical page addresses (2 MiB)
 * stored in one PMM page. Every allocated backing page has 1 reference in
 * mem/as.c's frame_refs owned by the shm object, plus 1 reference per mapped
 * PTE across any number of processes.
 *
 * Teardown invariant:
 *   - Each open fd holds 1 count in obj->fd_refs.
 *   - Each VMA_SHM mapping holds 1 count in obj->vma_refs (retained on mmap,
 *     fork, and VMA split; released AFTER PTE teardown in munmap / as_destroy).
 *   - When fd_refs == 0 && vma_refs == 0 && unlinked != 0, shm_destroy_obj()
 *     releases the object's reference on every backing page (as_frame_put),
 *     returning all pages to PMM with zero leaks and zero double-frees.
 * ------------------------------------------------------------------------- */

enum {
    SHM_MAX_OBJS  = 16,
    SHM_OPEN_MAX  = 32,
    SHM_NAME_MAX  = 64,
    SHM_MAX_PAGES = 512,            /* 512 * 4096 = 2 MiB per shm object */
    SHM_PAGE_SIZE = 4096,

    FH_SHM_BASE   = 0x01000000u,

    SHM_O_CREAT   = 0x40,
    SHM_O_EXCL    = 0x80,
    SHM_O_TRUNC   = 0x200,

    SHM_SEEK_SET  = 0,
    SHM_SEEK_CUR  = 1,
    SHM_SEEK_END  = 2
};

static const u64 SHM_HHDM_BASE = 0xFFFF800000000000ULL;

struct shm_obj {
    u32 used;
    u32 unlinked;
    u32 fd_refs;
    u32 vma_refs;
    u64 size;
    u64 pages_pa;
    char name[SHM_NAME_MAX];
};

struct shm_handle {
    u32 used;
    u32 refs;
    u32 obj_idx;
    u64 off;
};

static volatile u32 shm_lock;
static struct shm_obj shm_objs[SHM_MAX_OBJS];
static struct shm_handle shm_handles[SHM_OPEN_MAX];

extern void spin_lock(volatile u32 *lock);
extern void spin_unlock(volatile u32 *lock);
extern u64 cpu_irq_save(void);
extern void cpu_irq_restore(u64 flags);

static u32 shm_parse_name(const char *path, char *out) {
    static const char prefix[10] = "/dev/shm/";
    u32 i;
    u32 n = 0;
    for (i = 0; i < 9; i++) {
        if (path[i] != prefix[i]) {
            return 0;
        }
    }
    if (path[9] == 0) {
        return 0;
    }
    while (path[9 + n] != 0) {
        char c = path[9 + n];
        if (c == '/' || n + 1 >= SHM_NAME_MAX) {
            return 0;
        }
        out[n] = c;
        n = n + 1u;
    }
    out[n] = 0;
    return 1;
}

static u32 shm_str_eq(const char *a, const char *b) {
    u32 i = 0;
    while (a[i] != 0 && b[i] != 0) {
        if (a[i] != b[i]) {
            return 0;
        }
        i = i + 1u;
    }
    return a[i] == b[i] ? 1u : 0u;
}

static u64 *shm_page_table(struct shm_obj *o) {
    return (u64 *)(SHM_HHDM_BASE + o->pages_pa);
}

static void shm_zero_page(u64 pa) {
    volatile u64 *p = (volatile u64 *)(SHM_HHDM_BASE + pa);
    u32 i;
    for (i = 0; i < 512; i++) {
        p[i] = 0;
    }
}

void shm_init(void) {
    u32 i;
    for (i = 0; i < SHM_MAX_OBJS; i++) {
        struct shm_obj *o = &shm_objs[i];
        o->used = 0;
        o->unlinked = 0;
        o->fd_refs = 0;
        o->vma_refs = 0;
        o->size = 0;
        o->pages_pa = 0;
        o->name[0] = 0;
    }
    for (i = 0; i < SHM_OPEN_MAX; i++) {
        struct shm_handle *h = &shm_handles[i];
        h->used = 0;
        h->refs = 0;
        h->obj_idx = 0;
        h->off = 0;
    }
}

u32 shm_is_path(const char *path) {
    char tmp[SHM_NAME_MAX];
    return shm_parse_name(path, tmp);
}

u32 shm_fh_is(u32 fh) {
    return (fh & FH_SHM_BASE) != 0 && (fh & 0xFE000000u) == 0;
}

static u32 shm_fh_slot(u32 fh) {
    return fh & ~FH_SHM_BASE;
}

/* Detach a dead shm_obj's page list under shm_lock, then release frames
 * outside shm_lock (respecting lock order: never take ref_lock under shm_lock
 * if anything else could invert; actually ref_lock is a leaf lock, but doing
 * the bulk release outside shm_lock is even cleaner). */
static void shm_free_pages_table(u64 pages_pa) {
    u64 *pt = (u64 *)(SHM_HHDM_BASE + pages_pa);
    u32 i;
    for (i = 0; i < SHM_MAX_PAGES; i++) {
        u64 pa = pt[i];
        if (pa != 0) {
            pt[i] = 0;
            mem.as_frame_put(pa);
        }
    }
    mem.pmm_free_page(pages_pa);
}

static u64 shm_try_reap_locked(struct shm_obj *o) {
    if (o->used && o->unlinked && o->fd_refs == 0 && o->vma_refs == 0) {
        u64 pa = o->pages_pa;
        o->used = 0;
        o->unlinked = 0;
        o->size = 0;
        o->pages_pa = 0;
        o->name[0] = 0;
        return pa;
    }
    return 0;
}

static u64 shm_ensure_page_locked(struct shm_obj *o, u32 idx) {
    u64 *pt;
    u64 pa;
    if (idx >= SHM_MAX_PAGES || o->pages_pa == 0) {
        return 0;
    }
    pt = shm_page_table(o);
    pa = pt[idx];
    if (pa != 0) {
        return pa;
    }
    pa = mem.pmm_alloc_page();
    if (pa == 0) {
        return 0;
    }
    shm_zero_page(pa);
    mem.as_frame_set_ref(pa, 1);
    pt[idx] = pa;
    return pa;
}

u32 shm_open(const char *path, u32 open_flags) {
    char name[SHM_NAME_MAX];
    u64 flags;
    u32 i;
    u32 found = SHM_MAX_OBJS;
    u32 free_obj = SHM_MAX_OBJS;
    u32 hslot = SHM_OPEN_MAX;
    u64 trunc_pages[SHM_MAX_PAGES];
    u32 n_trunc = 0;

    if (!shm_parse_name(path, name)) {
        return 0;
    }
    flags = cpu_irq_save();
    spin_lock(&shm_lock);
    for (i = 0; i < SHM_MAX_OBJS; i++) {
        struct shm_obj *o = &shm_objs[i];
        if (o->used) {
            if (!o->unlinked && shm_str_eq(o->name, name)) {
                found = i;
            }
        } else if (free_obj == SHM_MAX_OBJS) {
            free_obj = i;
        }
    }
    if (found < SHM_MAX_OBJS) {
        if ((open_flags & (SHM_O_CREAT | SHM_O_EXCL)) == (SHM_O_CREAT | SHM_O_EXCL)) {
            spin_unlock(&shm_lock);
            cpu_irq_restore(flags);
            return 0;
        }
    } else {
        u64 table_pa;
        if ((open_flags & SHM_O_CREAT) == 0 || free_obj >= SHM_MAX_OBJS) {
            spin_unlock(&shm_lock);
            cpu_irq_restore(flags);
            return 0;
        }
        table_pa = mem.pmm_alloc_page();
        if (table_pa == 0) {
            spin_unlock(&shm_lock);
            cpu_irq_restore(flags);
            return 0;
        }
        shm_zero_page(table_pa);
        {
            struct shm_obj *o = &shm_objs[free_obj];
            u32 k = 0;
            o->used = 1;
            o->unlinked = 0;
            o->fd_refs = 0;
            o->vma_refs = 0;
            o->size = 0;
            o->pages_pa = table_pa;
            while (name[k] != 0) {
                o->name[k] = name[k];
                k = k + 1u;
            }
            o->name[k] = 0;
        }
        found = free_obj;
    }
    for (i = 0; i < SHM_OPEN_MAX; i++) {
        if (!shm_handles[i].used) {
            hslot = i;
            break;
        }
    }
    if (hslot >= SHM_OPEN_MAX) {
        spin_unlock(&shm_lock);
        cpu_irq_restore(flags);
        return 0;
    }
    {
        struct shm_obj *o = &shm_objs[found];
        struct shm_handle *h = &shm_handles[hslot];
        if ((open_flags & SHM_O_TRUNC) != 0 && o->vma_refs == 0) {
            u64 *pt = shm_page_table(o);
            for (i = 0; i < SHM_MAX_PAGES; i++) {
                if (pt[i] != 0) {
                    trunc_pages[n_trunc] = pt[i];
                    n_trunc = n_trunc + 1u;
                    pt[i] = 0;
                }
            }
            o->size = 0;
        }
        o->fd_refs = o->fd_refs + 1u;
        h->used = 1;
        h->refs = 1;
        h->obj_idx = found;
        h->off = 0;
    }
    spin_unlock(&shm_lock);
    cpu_irq_restore(flags);
    for (i = 0; i < n_trunc; i++) {
        mem.as_frame_put(trunc_pages[i]);
    }
    return FH_SHM_BASE | hslot;
}

u32 shm_unlink(const char *path) {
    char name[SHM_NAME_MAX];
    u64 flags;
    u32 i;
    u64 reap_pa = 0;
    u32 found = 0;
    if (!shm_parse_name(path, name)) {
        return 0;
    }
    flags = cpu_irq_save();
    spin_lock(&shm_lock);
    for (i = 0; i < SHM_MAX_OBJS; i++) {
        struct shm_obj *o = &shm_objs[i];
        if (o->used && !o->unlinked && shm_str_eq(o->name, name)) {
            o->unlinked = 1;
            o->name[0] = 0;
            reap_pa = shm_try_reap_locked(o);
            found = 1;
            break;
        }
    }
    spin_unlock(&shm_lock);
    cpu_irq_restore(flags);
    if (reap_pa != 0) {
        shm_free_pages_table(reap_pa);
    }
    return found;
}

u32 shm_retain(u32 fh) {
    u32 s;
    u64 flags;
    if (!shm_fh_is(fh)) {
        return 0;
    }
    s = shm_fh_slot(fh);
    if (s >= SHM_OPEN_MAX) {
        return 0;
    }
    flags = cpu_irq_save();
    spin_lock(&shm_lock);
    {
        struct shm_handle *h = &shm_handles[s];
        if (h->used) {
            h->refs = h->refs + 1u;
            spin_unlock(&shm_lock);
            cpu_irq_restore(flags);
            return 1;
        }
    }
    spin_unlock(&shm_lock);
    cpu_irq_restore(flags);
    return 0;
}

u32 shm_close(u32 fh) {
    u32 s;
    u64 flags;
    u64 reap_pa = 0;
    if (!shm_fh_is(fh)) {
        return 0;
    }
    s = shm_fh_slot(fh);
    if (s >= SHM_OPEN_MAX) {
        return 0;
    }
    flags = cpu_irq_save();
    spin_lock(&shm_lock);
    {
        struct shm_handle *h = &shm_handles[s];
        if (!h->used) {
            spin_unlock(&shm_lock);
            cpu_irq_restore(flags);
            return 0;
        }
        if (h->refs > 1u) {
            h->refs = h->refs - 1u;
        } else {
            struct shm_obj *o = &shm_objs[h->obj_idx];
            h->used = 0;
            h->refs = 0;
            h->off = 0;
            if (o->fd_refs > 0) {
                o->fd_refs = o->fd_refs - 1u;
            }
            reap_pa = shm_try_reap_locked(o);
        }
    }
    spin_unlock(&shm_lock);
    cpu_irq_restore(flags);
    if (reap_pa != 0) {
        shm_free_pages_table(reap_pa);
    }
    return 1;
}

u32 shm_ftruncate(u32 fh, u64 length) {
    u32 s;
    u64 flags;
    u64 old_pages;
    u64 new_pages;
    u64 drop[SHM_MAX_PAGES];
    u32 n_drop = 0;
    u32 i;
    if (!shm_fh_is(fh)) {
        return 0;
    }
    if (length > (u64)SHM_MAX_PAGES * (u64)SHM_PAGE_SIZE) {
        return 0;
    }
    s = shm_fh_slot(fh);
    if (s >= SHM_OPEN_MAX) {
        return 0;
    }
    flags = cpu_irq_save();
    spin_lock(&shm_lock);
    {
        struct shm_handle *h = &shm_handles[s];
        struct shm_obj *o;
        if (!h->used) {
            spin_unlock(&shm_lock);
            cpu_irq_restore(flags);
            return 0;
        }
        o = &shm_objs[h->obj_idx];
        old_pages = (o->size + 0xFFFULL) / SHM_PAGE_SIZE;
        new_pages = (length + 0xFFFULL) / SHM_PAGE_SIZE;
        if (new_pages < old_pages && o->vma_refs == 0) {
            u64 *pt = shm_page_table(o);
            for (i = (u32)new_pages; i < (u32)old_pages && i < SHM_MAX_PAGES; i++) {
                if (pt[i] != 0) {
                    drop[n_drop] = pt[i];
                    n_drop = n_drop + 1u;
                    pt[i] = 0;
                }
            }
        }
        o->size = length;
    }
    spin_unlock(&shm_lock);
    cpu_irq_restore(flags);
    for (i = 0; i < n_drop; i++) {
        mem.as_frame_put(drop[i]);
    }
    return 1;
}

u64 shm_size(u32 fh) {
    u32 s;
    u64 flags;
    u64 sz = 0;
    if (!shm_fh_is(fh)) {
        return 0;
    }
    s = shm_fh_slot(fh);
    if (s >= SHM_OPEN_MAX) {
        return 0;
    }
    flags = cpu_irq_save();
    spin_lock(&shm_lock);
    if (shm_handles[s].used) {
        sz = shm_objs[shm_handles[s].obj_idx].size;
    }
    spin_unlock(&shm_lock);
    cpu_irq_restore(flags);
    return sz;
}

u64 shm_lseek(u32 fh, u64 off, u32 whence) {
    u32 s;
    u64 flags;
    i64 base;
    i64 next;
    if (!shm_fh_is(fh)) {
        return (u64)(-1);
    }
    s = shm_fh_slot(fh);
    if (s >= SHM_OPEN_MAX) {
        return (u64)(-1);
    }
    flags = cpu_irq_save();
    spin_lock(&shm_lock);
    {
        struct shm_handle *h = &shm_handles[s];
        if (!h->used) {
            spin_unlock(&shm_lock);
            cpu_irq_restore(flags);
            return (u64)(-1);
        }
        if (whence == SHM_SEEK_SET) {
            base = 0;
        } else if (whence == SHM_SEEK_CUR) {
            base = (i64)h->off;
        } else if (whence == SHM_SEEK_END) {
            base = (i64)shm_objs[h->obj_idx].size;
        } else {
            spin_unlock(&shm_lock);
            cpu_irq_restore(flags);
            return (u64)(-1);
        }
        next = base + (i64)off;
        if (next < 0) {
            spin_unlock(&shm_lock);
            cpu_irq_restore(flags);
            return (u64)(-1);
        }
        h->off = (u64)next;
        spin_unlock(&shm_lock);
        cpu_irq_restore(flags);
        return (u64)next;
    }
}

u64 shm_read(u32 fh, char *kbuf, u64 len) {
    u32 s;
    u64 flags;
    u64 done = 0;
    if (!shm_fh_is(fh)) {
        return (u64)(-1);
    }
    s = shm_fh_slot(fh);
    if (s >= SHM_OPEN_MAX) {
        return (u64)(-1);
    }
    flags = cpu_irq_save();
    spin_lock(&shm_lock);
    {
        struct shm_handle *h = &shm_handles[s];
        struct shm_obj *o;
        u64 *pt;
        if (!h->used) {
            spin_unlock(&shm_lock);
            cpu_irq_restore(flags);
            return (u64)(-1);
        }
        o = &shm_objs[h->obj_idx];
        pt = shm_page_table(o);
        while (done < len && h->off < o->size) {
            u32 pidx = (u32)(h->off / SHM_PAGE_SIZE);
            u64 poff = h->off % SHM_PAGE_SIZE;
            u64 chunk = SHM_PAGE_SIZE - poff;
            u64 rem_file = o->size - h->off;
            u64 rem_req = len - done;
            u64 pa;
            u64 k;
            if (chunk > rem_file) chunk = rem_file;
            if (chunk > rem_req) chunk = rem_req;
            pa = pidx < SHM_MAX_PAGES ? pt[pidx] : 0;
            if (pa == 0) {
                for (k = 0; k < chunk; k++) {
                    kbuf[done + k] = 0;
                }
            } else {
                const u8 *src = (const u8 *)(SHM_HHDM_BASE + pa + poff);
                for (k = 0; k < chunk; k++) {
                    kbuf[done + k] = (char)src[k];
                }
            }
            done = done + chunk;
            h->off = h->off + chunk;
        }
    }
    spin_unlock(&shm_lock);
    cpu_irq_restore(flags);
    return done;
}

u64 shm_write(u32 fh, const char *kbuf, u64 len) {
    u32 s;
    u64 flags;
    u64 done = 0;
    u64 max_bytes = (u64)SHM_MAX_PAGES * (u64)SHM_PAGE_SIZE;
    if (!shm_fh_is(fh)) {
        return (u64)(-1);
    }
    s = shm_fh_slot(fh);
    if (s >= SHM_OPEN_MAX) {
        return (u64)(-1);
    }
    flags = cpu_irq_save();
    spin_lock(&shm_lock);
    {
        struct shm_handle *h = &shm_handles[s];
        struct shm_obj *o;
        if (!h->used) {
            spin_unlock(&shm_lock);
            cpu_irq_restore(flags);
            return (u64)(-1);
        }
        o = &shm_objs[h->obj_idx];
        while (done < len && h->off < max_bytes) {
            u32 pidx = (u32)(h->off / SHM_PAGE_SIZE);
            u64 poff = h->off % SHM_PAGE_SIZE;
            u64 chunk = SHM_PAGE_SIZE - poff;
            u64 rem_req = len - done;
            u64 pa;
            u8 *dst;
            u64 k;
            if (chunk > rem_req) chunk = rem_req;
            pa = shm_ensure_page_locked(o, pidx);
            if (pa == 0) {
                break;
            }
            dst = (u8 *)(SHM_HHDM_BASE + pa + poff);
            for (k = 0; k < chunk; k++) {
                dst[k] = (u8)kbuf[done + k];
            }
            done = done + chunk;
            h->off = h->off + chunk;
            if (h->off > o->size) {
                o->size = h->off;
            }
        }
    }
    spin_unlock(&shm_lock);
    cpu_irq_restore(flags);
    return done;
}

/* Prepare a VMA_SHM mapping: validates bounds and acquires 1 vma_ref on the
 * shm object. Caller must call shm_vma_release(*shm_id_out) if VMA creation
 * subsequently fails. */
u32 shm_mmap_prepare(u32 fh, u64 off, u64 alen, u32 *shm_id_out) {
    u32 s;
    u64 flags;
    u64 max_len;
    if (!shm_fh_is(fh) || shm_id_out == 0 || alen == 0 || (off & 0xFFFULL) != 0) {
        return 0;
    }
    s = shm_fh_slot(fh);
    if (s >= SHM_OPEN_MAX) {
        return 0;
    }
    flags = cpu_irq_save();
    spin_lock(&shm_lock);
    {
        struct shm_handle *h = &shm_handles[s];
        struct shm_obj *o;
        if (!h->used) {
            spin_unlock(&shm_lock);
            cpu_irq_restore(flags);
            return 0;
        }
        o = &shm_objs[h->obj_idx];
        max_len = (o->size + 0xFFFULL) & ~0xFFFULL;
        if (max_len == 0 || off >= max_len || alen > max_len - off) {
            spin_unlock(&shm_lock);
            cpu_irq_restore(flags);
            return 0;
        }
        o->vma_refs = o->vma_refs + 1u;
        *shm_id_out = h->obj_idx + 1u;
    }
    spin_unlock(&shm_lock);
    cpu_irq_restore(flags);
    return 1;
}

/* Hook called by mem/as.c on VMA_SHM page fault: ensures the backing physical
 * page exists (with ref=1 owned by shm_obj) and increments frame_refs by 1
 * for the newly installed PTE. */
u64 shm_vma_fault_page(u32 shm_id, u64 off) {
    u32 idx;
    u32 pidx;
    u64 flags;
    u64 pa = 0;
    if (shm_id == 0 || shm_id > SHM_MAX_OBJS) {
        return 0;
    }
    idx = shm_id - 1u;
    pidx = (u32)(off / SHM_PAGE_SIZE);
    flags = cpu_irq_save();
    spin_lock(&shm_lock);
    {
        struct shm_obj *o = &shm_objs[idx];
        u64 max_len = (o->size + 0xFFFULL) & ~0xFFFULL;
        if (o->used && off < max_len) {
            pa = shm_ensure_page_locked(o, pidx);
            if (pa != 0) {
                mem.as_frame_inc_ref(pa);
            }
        }
    }
    spin_unlock(&shm_lock);
    cpu_irq_restore(flags);
    return pa;
}

void shm_vma_retain(u32 shm_id) {
    u64 flags;
    if (shm_id == 0 || shm_id > SHM_MAX_OBJS) {
        return;
    }
    flags = cpu_irq_save();
    spin_lock(&shm_lock);
    {
        struct shm_obj *o = &shm_objs[shm_id - 1u];
        if (o->used) {
            o->vma_refs = o->vma_refs + 1u;
        }
    }
    spin_unlock(&shm_lock);
    cpu_irq_restore(flags);
}

void shm_vma_release(u32 shm_id) {
    u64 flags;
    u64 reap_pa = 0;
    if (shm_id == 0 || shm_id > SHM_MAX_OBJS) {
        return;
    }
    flags = cpu_irq_save();
    spin_lock(&shm_lock);
    {
        struct shm_obj *o = &shm_objs[shm_id - 1u];
        if (o->used && o->vma_refs > 0) {
            o->vma_refs = o->vma_refs - 1u;
            reap_pa = shm_try_reap_locked(o);
        }
    }
    spin_unlock(&shm_lock);
    cpu_irq_restore(flags);
    if (reap_pa != 0) {
        shm_free_pages_table(reap_pa);
    }
}
