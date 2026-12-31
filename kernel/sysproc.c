package kernel;
import drivers;
import fs;
import mem;
import types;

typedef types.uint32_t u32;
typedef types.uint64_t u64;
typedef types.int32_t s32;
typedef types.int64_t i64;

/* ---------------------------------------------------------------------------
 * Memory and (later) process-life syscalls: brk / mmap.
 * wait4 and execve join this file in their slices.
 * ------------------------------------------------------------------------- */

enum {
    MAP_SHARED    = 0x01,
    MAP_PRIVATE   = 0x02,
    MAP_FIXED     = 0x10,
    MAP_ANONYMOUS = 0x20,
    MAP_HUGETLB   = 0x40000,

    ENOSYS_NEG    = (u64)-38
};

extern u64 sched_current_as_h(void);
extern u32 sched_current_pid(void);
extern u32 sched_current_tid(void);
extern void sched_set_clear_child_tid(u64 addr);
extern u32 sched_fd_get(u32 idx);
extern u32 fb_fh_is(u32 fh);
extern u32 fb_mmap_params(u32 fh, u64 off, u64 alen, u64 *phys_out);
extern u32 shm_fh_is(u32 fh);
extern u32 shm_mmap_prepare(u32 fh, u64 off, u64 alen, u32 *shm_id_out);
extern void shm_vma_release(u32 shm_id);
extern u32 pipe_fh_is(u32 fh);
extern u32 sock_fh_is(u32 fh);
extern void sched_sleep(u64 chan);
extern u32 sched_wakeup_n(u64 chan, u32 n);
extern u32 sched_should_eintr(void);
extern u32 sched_should_eintr_timer(void);
extern void sched_set_oom_score_adj(s32 adj);
extern u32 sched_get_oom_score_adj_u32(void);

/* Fill one page for a VMA_FILE fault. Returns 1 on success (partial/EOF OK). */

/* Write one dirty MAP_SHARED file page back to its inode. */
u32 as_file_page_writeback(u32 fs_kind, u32 ino, u64 file_off, u64 page_kva) {
    const char *src = (const char *)page_kva;
    if (ino == 0 || src == 0) {
        return 0;
    }
    if (fs_kind == 1) {
        u64 n = fs.ext2_ino_pwrite(ino, file_off, src, 4096);
        return (i64)n >= 0 ? 1 : 0;
    }
    {
        u64 n = fs.fs_ino_pwrite(ino, file_off, src, 4096);
        return (i64)n >= 0 ? 1 : 0;
    }
}

u32 as_file_page_fill(u32 fs_kind, u32 ino, u64 file_off, u64 page_kva) {
    char *dst = (char *)page_kva;
    u32 i;
    for (i = 0; i < 4096; i++) {
        dst[i] = 0;
    }
    if (fs_kind == 1) {
        /* Ext2 */
        u64 n = fs.ext2_ino_pread(ino, file_off, dst, 4096);
        if ((i64)n < 0) {
            return 0;
        }
        return 1;
    }
    /* Ramfs: direct inode data window. */
    {
        u64 sz = fs.fs_ino_size(ino);
        u64 src = fs.fs_ino_data(ino);
        u64 n;
        u64 k;
        if (src == 0 && sz != 0) {
            return 0;
        }
        if (file_off >= sz) {
            return 1; /* past EOF: leave zeros */
        }
        n = sz - file_off;
        if (n > 4096) {
            n = 4096;
        }
        for (k = 0; k < n; k++) {
            dst[k] = ((const char *)src)[file_off + k];
        }
        return 1;
    }
}

/* void *mmap(addr, len, prot, flags, fd, off):
 *  - MAP_PRIVATE|MAP_ANONYMOUS: demand-zero window (PROT_NONE reserved OK)
 *  - MAP_SHARED|MAP_ANONYMOUS: shm-style shared anon (keep W across fork)
 *  - MAP_PRIVATE / MAP_SHARED + regular file: VMA_FILE demand paging
 *    (MAP_SHARED shares frames across fork; dirty pages write back on munmap).
 *  - MAP_FIXED: anon (ASAN) or file at a caller-chosen page-aligned VA;
 *    overlaps rejected (no silent unmap / no MAP_FIXED replace).
 *  - Non-zero addr without MAP_FIXED is a hint (try VA, else kernel pick).
 * off must be page-aligned for file maps. */
u64 sys_mmap(u64 addr, u64 len, u64 prot, u64 flags, u64 fd, u64 off) {
    u64 va;
    u64 as;
    u32 anon;
    u32 shared;
    u32 priv;
    if (len == 0) {
        return (u64)(-1);
    }
    shared = (flags & MAP_SHARED) != 0;
    priv = (flags & MAP_PRIVATE) != 0;
    if (shared == priv) {
        /* Exactly one of SHARED/PRIVATE required (Linux allows neither as
         * EINVAL; both is also invalid). */
        return (u64)(-1);
    }
    anon = (flags & MAP_ANONYMOUS) != 0;
    as = sched_current_as_h();
    if (as == 0) {
        return (u64)(-1);
    }

    if (anon) {
        if ((flags & MAP_HUGETLB) != 0) {
            if (shared) {
                return (u64)(-1);
            }
            va = mem.as_mmap_huge_h(as, addr, len, (u32)prot);
            return va == 0 ? (u64)(-1) : va;
        }
        if (off != 0) {
            return (u64)(-1);
        }
        /* fd is an int in the Linux ABI; a 32-bit -1 moved by user code may
         * arrive as 0x00000000'FFFFFFFF rather than a sign-extended register. */
        if ((s32)(fd & 0xFFFFFFFFULL) != -1) {
            return (u64)(-1);
        }
        if (flags & MAP_FIXED) {
            /* ASAN shadow stays MAP_PRIVATE; reject SHARED+FIXED for now. */
            if (shared) {
                return (u64)(-1);
            }
            va = mem.as_mmap_fixed_h(as, addr, len, (u32)prot);
            return va == 0 ? (u64)(-1) : va;
        }
        /* addr==0 => auto; addr!=0 => POSIX hint (fallback on overlap). */
        va = mem.as_mmap_anon_h(as, addr, len, (u32)prot, shared);
        return va == 0 ? (u64)(-1) : va;
    }

    /* File-backed: true VMA_FILE demand paging (MAP_FIXED + addr hint). */
    {
        u32 fh;
        u32 ino;
        u32 fs_kind;
        u32 is_fixed;
        u64 alen;
        u64 req_addr;
        if ((off & 0xFFF) != 0) {
            return (u64)(-1);
        }
        is_fixed = (flags & MAP_FIXED) != 0 ? 1 : 0;
        if (is_fixed) {
            if (addr == 0 || (addr & 0xFFF) != 0) {
                return (u64)(-1);
            }
            req_addr = addr;
        } else {
            req_addr = addr;         /* 0 = auto, else hint */
        }
        if ((s32)(fd & 0xFFFFFFFFULL) < 0 || (fd & 0xFFFFFFFFULL) >= 16) {
            return (u64)(-1);
        }
        fh = sched_fd_get((u32)(fd & 0xFFFFFFFFULL));
        if (fh == 0xFFFFFFFF || pipe_fh_is(fh) || sock_fh_is(fh)) {
            return (u64)(-1);
        }
        alen = (len + 0xFFF) & ~0xFFFULL;
        if (alen == 0) {
            return (u64)(-1);
        }
        if (fb_fh_is(fh)) {
            u64 fb_pa = 0;
            if (!shared || !fb_mmap_params(fh, off, alen, &fb_pa)) {
                return (u64)(-1);
            }
            va = mem.as_mmap_mmio_h(as, req_addr, alen, (u32)prot, fb_pa, is_fixed);
            return va == 0 ? (u64)(-1) : va;
        }
        if (shm_fh_is(fh)) {
            u32 shm_id = 0;
            if (!shared || !shm_mmap_prepare(fh, off, alen, &shm_id)) {
                return (u64)(-1);
            }
            va = mem.as_mmap_shm_h(as, req_addr, alen, (u32)prot, shm_id, off, is_fixed);
            if (va == 0) {
                shm_vma_release(shm_id);
                return (u64)(-1);
            }
            return va;
        }
        if (!fs.ext2_fh_is(fh) && !fs.fs_file_is_mmapable(fh)) {
            return (u64)(-1);         /* console/null/zero/dir */
        }
        if (fs.ext2_fh_is(fh) ? fs.ext2_file_is_dir(fh) : fs.fs_file_is_dir(fh)) {
            return (u64)(-1);
        }
        alen = (len + 0xFFF) & ~0xFFFULL;
        if (alen == 0) {
            return (u64)(-1);
        }
        if (fs.ext2_fh_is(fh)) {
            fs_kind = 1;
            ino = fs.ext2_fh_ino(fh);
        } else {
            fs_kind = 0;
            ino = fs.fs_file_ino(fh);
        }
        if (ino == 0) {
            return (u64)(-1);
        }
        va = mem.as_mmap_file_h(as, req_addr, alen, (u32)prot, shared,
                               fs_kind, ino, off, is_fixed);
        return va == 0 ? (u64)(-1) : va;
    }
}

/* int mprotect(addr, len, prot): change VMA prot on a page-aligned range. */
u64 sys_mprotect(u64 addr, u64 len, u64 prot) {
    return mem.as_mprotect_h(sched_current_as_h(), addr, len, (u32)prot)
           ? 0 : (u64)(-1);
}

u64 sys_brk(u64 newbrk) {
    return mem.as_brk_h(sched_current_as_h(), newbrk);
}

/* Fakeos nr 529: set/get OOM victim score (higher => kill first under OOM). */
u64 sys_oom_score_adj(u64 op, u64 val) {
    if (op == 0) {
        return (u64)sched_get_oom_score_adj_u32();
    }
    if (op == 1) {
        s32 adj = (s32)(val & 0xFFFFFFFFu);
        sched_set_oom_score_adj(adj);
        return 0;
    }
    return (u64)(-22);
}

/* int munmap(addr, len): page-aligned range inside one VMA. */
u64 sys_munmap(u64 addr, u64 len) {
    return mem.as_munmap_h(sched_current_as_h(), addr, len)
           ? 0 : (u64)(-1);
}

/* chmod(2): update Ramfs/Ext2 permission bits (no ACL / capability model). */
u64 sys_chmod(u64 upath, u64 mode) {
    char path[512];
    extern u32 copy_user_path_follow(char *dst, u64 upath, u32 follow);
    if (!copy_user_path_follow(path, upath, 1)) {
        return (u64)(-1);
    }
    if (fs.ext2_is_mnt_path(path)) {
        if (!fs.ext2_mounted() || !fs.ext2_chmod(path, (u32)mode)) {
            return (u64)(-1);
        }
        return 0;
    }
    return fs.fs_chmod(path, (u32)mode) ? 0 : (u64)(-1);
}

/* umask(2): set process file-creation mask; return previous mask. */
u64 sys_umask(u64 mask) {
    extern u32 sched_umask_set(u32 mask);
    return (u64)sched_umask_set((u32)mask);
}

/* Credential stubs: processes start as root (uid/gid 0); login may drop. */
u64 sys_getuid(void) {
    extern u32 sched_current_uid(void);
    return (u64)sched_current_uid();
}

u64 sys_geteuid(void) {
    extern u32 sched_current_euid(void);
    return (u64)sched_current_euid();
}

u64 sys_getgid(void) {
    extern u32 sched_current_gid(void);
    return (u64)sched_current_gid();
}

u64 sys_getegid(void) {
    extern u32 sched_current_egid(void);
    return (u64)sched_current_egid();
}

static u32 cred_is_super(void) {
    extern u32 sched_current_euid(void);
    return sched_current_euid() == 0;
}

static u32 cred_uid_ok(u32 want) {
    extern u32 sched_current_uid(void);
    extern u32 sched_current_euid(void);
    if (cred_is_super()) {
        return 1;
    }
    return want == sched_current_uid() || want == sched_current_euid();
}

static u32 cred_gid_ok(u32 want) {
    extern u32 sched_current_gid(void);
    extern u32 sched_current_egid(void);
    if (cred_is_super()) {
        return 1;
    }
    return want == sched_current_gid() || want == sched_current_egid();
}

/* setuid(2): privileged sets real+effective; else only if uid is own ruid/euid. */
u64 sys_setuid(u64 uid) {
    extern void sched_set_uid(u32 uid);
    extern void sched_set_euid(u32 euid);
    extern u32 sched_current_uid(void);
    u32 u = (u32)uid;
    if (cred_is_super()) {
        sched_set_uid(u);
        sched_set_euid(u);
        return 0;
    }
    if (!cred_uid_ok(u)) {
        return (u64)(-1);
    }
    /* Unprivileged: match Linux-ish drop of euid to ruid when requested. */
    if (u == sched_current_uid()) {
        sched_set_euid(u);
        return 0;
    }
    return (u64)(-1);
}

u64 sys_setgid(u64 gid) {
    extern void sched_set_gid(u32 gid);
    extern void sched_set_egid(u32 egid);
    extern u32 sched_current_gid(void);
    u32 g = (u32)gid;
    if (cred_is_super()) {
        sched_set_gid(g);
        sched_set_egid(g);
        return 0;
    }
    if (!cred_gid_ok(g)) {
        return (u64)(-1);
    }
    if (g == sched_current_gid()) {
        sched_set_egid(g);
        return 0;
    }
    return (u64)(-1);
}

/* setreuid(2): (u32)-1 leaves a field unchanged. seteuid via setreuid(-1, e). */
u64 sys_setreuid(u64 ruid, u64 euid) {
    extern void sched_set_uid(u32 uid);
    extern void sched_set_euid(u32 euid);
    extern u32 sched_current_uid(void);
    extern u32 sched_current_euid(void);
    u32 cur_r = sched_current_uid();
    u32 cur_e = sched_current_euid();
    u32 new_r = (ruid == (u64)0xFFFFFFFFFFFFFFFFULL || ruid == (u64)0xFFFFFFFFUL)
                ? cur_r : (u32)ruid;
    u32 new_e = (euid == (u64)0xFFFFFFFFFFFFFFFFULL || euid == (u64)0xFFFFFFFFUL)
                ? cur_e : (u32)euid;
    if (!cred_is_super()) {
        if (!cred_uid_ok(new_r) || !cred_uid_ok(new_e)) {
            return (u64)(-1);
        }
    }
    sched_set_uid(new_r);
    sched_set_euid(new_e);
    return 0;
}

u64 sys_setregid(u64 rgid, u64 egid) {
    extern void sched_set_gid(u32 gid);
    extern void sched_set_egid(u32 egid);
    extern u32 sched_current_gid(void);
    extern u32 sched_current_egid(void);
    u32 cur_r = sched_current_gid();
    u32 cur_e = sched_current_egid();
    u32 new_r = (rgid == (u64)0xFFFFFFFFFFFFFFFFULL || rgid == (u64)0xFFFFFFFFUL)
                ? cur_r : (u32)rgid;
    u32 new_e = (egid == (u64)0xFFFFFFFFFFFFFFFFULL || egid == (u64)0xFFFFFFFFUL)
                ? cur_e : (u32)egid;
    if (!cred_is_super()) {
        if (!cred_gid_ok(new_r) || !cred_gid_ok(new_e)) {
            return (u64)(-1);
        }
    }
    sched_set_gid(new_r);
    sched_set_egid(new_e);
    return 0;
}

/* getgroups(2)/setgroups(2): supplementary gids; size 0 => return count. */
u64 sys_getgroups(u64 size, u64 list) {
    extern u32 sched_groups_get(u32 *dst, u32 n);
    extern u32 sched_current_ngroups(void);
    extern u64 sched_current_as_h(void);
    u32 ng;
    u32 tmp[8];
    u32 i;
    u64 as;
    ng = sched_current_ngroups();
    if (size == 0) {
        return (u64)ng;
    }
    if (size < (u64)ng) {
        return (u64)(-1);
    }
    if (sched_groups_get(tmp, 8) == 0xFFFFFFFF) {
        return (u64)(-1);
    }
    as = sched_current_as_h();
    if (as == 0 || list == 0 || !mem.as_user_range_ok(as, list, (u64)ng * 4)) {
        return (u64)(-1);
    }
    {
        volatile u32 *u = (volatile u32 *)list;
        for (i = 0; i < ng; i++) {
            u[i] = tmp[i];
        }
    }
    return (u64)ng;
}

u64 sys_setgroups(u64 size, u64 list) {
    extern u32 sched_groups_set(const u32 *src, u32 n);
    extern u64 sched_current_as_h(void);
    u32 tmp[8];
    u32 i;
    u64 as;
    if (!cred_is_super()) {
        return (u64)(-1);
    }
    if (size > 8) {
        return (u64)(-1);
    }
    if (size == 0) {
        return sched_groups_set(0, 0) ? 0 : (u64)(-1);
    }
    as = sched_current_as_h();
    if (as == 0 || list == 0 || !mem.as_user_range_ok(as, list, size * 4)) {
        return (u64)(-1);
    }
    {
        volatile u32 *u = (volatile u32 *)list;
        for (i = 0; i < (u32)size; i++) {
            tmp[i] = u[i];
        }
    }
    return sched_groups_set(tmp, (u32)size) ? 0 : (u64)(-1);
}

/* chown(2): update Ramfs/Ext2 owner; (u32)-1 leaves a field unchanged. */
u64 sys_chown(u64 upath, u64 uid, u64 gid) {
    char path[512];
    extern u32 copy_user_path_follow(char *dst, u64 upath, u32 follow);
    if (!copy_user_path_follow(path, upath, 1)) {
        return (u64)(-1);
    }
    if (fs.ext2_is_mnt_path(path)) {
        if (!fs.ext2_mounted() || !fs.ext2_chown(path, (u32)uid, (u32)gid)) {
            return (u64)(-1);
        }
        return 0;
    }
    return fs.fs_chown(path, (u32)uid, (u32)gid) ? 0 : (u64)(-1);
}

u64 sys_gettid(void) {
    return (u64)sched_current_tid();
}

/* set_tid_address(2): register CLEARTID word; returns caller's tid. */
u64 sys_set_tid_address(u64 tidptr) {
    u64 as;
    if (tidptr != 0) {
        if ((tidptr & 3ULL) != 0) {
            return (u64)(-22); /* EINVAL */
        }
        as = sched_current_as_h();
        if (as == 0 || !mem.as_user_range_ok(as, tidptr, 4)) {
            return (u64)(-22);
        }
    }
    sched_set_clear_child_tid(tidptr);
    return (u64)sched_current_tid();
}

enum {
    FUTEX_WAIT          = 0,
    FUTEX_WAKE          = 1,
    FUTEX_PRIVATE_FLAG  = 128,
    FUTEX_CLOCK_REALTIME = 256,
    EAGAIN_NEG          = (u64)-11,
    EINTR_NEG           = (u64)-4,
    EINVAL_NEG          = (u64)-22,
    ETIMEDOUT_NEG       = (u64)-110
};

/* futex(2): WAIT/WAKE (+ PRIVATE, + relative timespec timeout -> ETIMEDOUT).
 * Channel is the user VA; works for same-AS threads and MAP_SHARED across fork. */
extern void sched_wait_probe_point(u64 chan);
extern void sched_park_prepare(u64 chan);
extern void sched_timer_arm_ns(u64 abs_ns);
extern u64 sched_monotonic_ns(void);
extern u32 sched_park_commit(u64 chan, u32 nonrestartable);
enum { PARK_INTERRUPTED_F = 2, PARK_TIMED_OUT_F = 3 };

u64 sys_futex(u64 uaddr, u64 op, u64 val, u64 timeout, u64 uaddr2, u64 val3) {
    u64 as;
    u32 cmd;
    (void)uaddr2;
    (void)val3;

    if ((uaddr & 3ULL) != 0) {
        return EINVAL_NEG;
    }
    as = sched_current_as_h();
    if (as == 0 || !mem.as_user_range_ok(as, uaddr, 4)) {
        return EINVAL_NEG;
    }

    cmd = (u32)op & ~(u32)(FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME);
    if (cmd == FUTEX_WAIT) {
        u64 abs_ns = 0;
        volatile u32 *p;
        u32 cur;
        u32 pr;
        if (timeout != 0) {
            i64 tsec;
            i64 tnsec;
            u64 rel_ns;
            u64 now_ns;
            if (!mem.as_user_range_ok(as, timeout, 16)) {
                return EINVAL_NEG;
            }
            tsec = (i64)(*(volatile u64 *)timeout);
            tnsec = (i64)(*(volatile u64 *)(timeout + 8));
            if (tsec < 0 || tnsec < 0 || tnsec >= 1000000000) {
                return EINVAL_NEG;
            }
            if ((u64)tsec > (~0ULL - 1000000000ULL) / 1000000000ULL) {
                return EINVAL_NEG;
            }
            rel_ns = (u64)tsec * 1000000000ULL + (u64)tnsec;
            if (rel_ns == 0) {
                p = (volatile u32 *)uaddr;
                if (*p != (u32)val) {
                    return EAGAIN_NEG;
                }
                return ETIMEDOUT_NEG;
            }
            now_ns = sched_monotonic_ns();
            if (rel_ns > ~0ULL - 1ULL - now_ns) {
                return EINVAL_NEG;
            }
            abs_ns = now_ns + rel_ns;
            if (abs_ns == 0) abs_ns = 1;
        }
        p = (volatile u32 *)uaddr;
        cur = *p;
        if (cur != (u32)val) {
            return EAGAIN_NEG;
        }
        /* Register the park intent BEFORE the trusted injection point, then
         * commit in one run_lock transaction: a producer holding run_lock
         * (WAKE or sched_signal_send) either precedes the commit check — the
         * latch or pending-signal refusal is visible — or observes the
         * published sleeper. No user memory is read under run_lock. */
        sched_park_prepare(uaddr);
        if (abs_ns != 0) {
            sched_timer_arm_ns(abs_ns);
        }
        sched_wait_probe_point(uaddr);
        pr = sched_park_commit(uaddr, 0);
        if (pr == PARK_INTERRUPTED_F) {
            return EINTR_NEG;
        }
        if (pr == PARK_TIMED_OUT_F) {
            if (sched_should_eintr()) {
                return EINTR_NEG;
            }
            return ETIMEDOUT_NEG;
        }
        if (sched_should_eintr()) {
            return EINTR_NEG;
        }
        return 0;
    }
    if (cmd == FUTEX_WAKE) {
        u32 n = (u32)val;
        if (n == 0) {
            return 0;
        }
        return (u64)sched_wakeup_n(uaddr, n);
    }
    return ENOSYS_NEG;
}

/* ---------------------------------------------------------------------------
 * Interactive POSIX basics: getppid / uname / nanosleep / clock_gettime
 * ------------------------------------------------------------------------- */

extern u64 sched_clock_ticks(void);
extern u64 nanosleep_chan;
extern void sched_yield(void);
extern u32 sched_sleep_deadline(u64 abs_ticks, u64 abs_ns);
extern void sched_check_signals(void);
extern u32 sched_current_ppid(void);

enum {
    CLOCK_REALTIME_ID  = 0,
    CLOCK_MONOTONIC_ID = 1,
    CLOCK_BOOTTIME_ID  = 7,
    UTS_LEN            = 65,
    UTS_SIZE           = 390,   /* 6 * 65 Linux x86-64 utsname */
    NS_PER_SEC         = 1000000000,
    NS_PER_TICK        = 10000000, /* 100 Hz LAPIC timer */
    TICKS_PER_SEC      = 100
};

u64 sys_getppid(void) {
    return (u64)sched_current_ppid();
}

static void uts_put(char *dst, const char *s) {
    u32 i = 0;
    while (s[i] != 0 && i + 1 < UTS_LEN) {
        dst[i] = s[i];
        i++;
    }
    while (i < UTS_LEN) {
        dst[i] = 0;
        i++;
    }
}

/* uname(2): Linux x86-64 struct utsname, 6 fields of 65 bytes. */
u64 sys_uname(u64 ubuf) {
    u64 as = sched_current_as_h();
    char *dst;
    if (as == 0 || ubuf == 0 || !mem.as_user_range_ok(as, ubuf, UTS_SIZE)) {
        return (u64)(-1);
    }
    dst = (char *)ubuf;
    uts_put(dst + 0 * UTS_LEN, "fakeos");
    uts_put(dst + 1 * UTS_LEN, "fakeos");
    uts_put(dst + 2 * UTS_LEN, "0.1.0");
    uts_put(dst + 3 * UTS_LEN, "daily-driver");
    uts_put(dst + 4 * UTS_LEN, "x86_64");
    uts_put(dst + 5 * UTS_LEN, "(none)");
    return 0;
}

static void ticks_to_timespec(u64 ticks, volatile u64 *sec_p, volatile u64 *nsec_p) {
    *sec_p = ticks / TICKS_PER_SEC;
    *nsec_p = (ticks % TICKS_PER_SEC) * NS_PER_TICK;
}

static void ns_to_timespec(u64 ns, volatile u64 *sec_p, volatile u64 *nsec_p) {
    *sec_p = ns / NS_PER_SEC;
    *nsec_p = ns % NS_PER_SEC;
}

extern u64 tsc_hz(void);
extern u64 tsc_ns(void);

/* Monotonic nanoseconds since boot (TSC when calibrated, else 100 Hz tick). */
static u64 mono_now_ns(void) {
    if (tsc_hz() != 0) {
        return tsc_ns();
    }
    return sched_clock_ticks() * (u64)NS_PER_TICK;
}

/* Wall-clock UTC timespec from CMOS RTC boot epoch + monotonic delta. */
static void realtime_now_timespec(volatile u64 *sec_p, volatile u64 *nsec_p) {
    u64 mono = mono_now_ns();
    if (drivers.rtc_present()) {
        u64 base_mono = drivers.rtc_boot_mono_ns();
        u64 elapsed = mono >= base_mono ? (mono - base_mono) : 0;
        *sec_p = drivers.rtc_boot_epoch() + elapsed / (u64)NS_PER_SEC;
        *nsec_p = elapsed % (u64)NS_PER_SEC;
    } else {
        ns_to_timespec(mono, sec_p, nsec_p);
    }
}

/* clock_gettime(2) monotonic core (also exercised directly by host unit tests). */
u64 sys_clock_gettime(u64 clockid, u64 utp) {
    u64 as = sched_current_as_h();
    u64 ticks;
    if (as == 0 || utp == 0 || !mem.as_user_range_ok(as, utp, 16)) {
        return (u64)(-1);
    }
    if (clockid != CLOCK_REALTIME_ID && clockid != CLOCK_MONOTONIC_ID
        && clockid != CLOCK_BOOTTIME_ID) {
        return EINVAL_NEG;
    }
    if (tsc_hz() != 0) {
        ns_to_timespec(tsc_ns(), (volatile u64 *)utp, (volatile u64 *)(utp + 8));
        return 0;
    }
    ticks = sched_clock_ticks();
    ticks_to_timespec(ticks, (volatile u64 *)utp, (volatile u64 *)(utp + 8));
    return 0;
}

/* clock_gettime(2) syscall entry: CMOS RTC UTC wall clock for CLOCK_REALTIME,
 * monotonic TSC/LAPIC clock for CLOCK_MONOTONIC and CLOCK_BOOTTIME. */
u64 sys_clock_gettime_rtc(u64 clockid, u64 utp) {
    u64 as = sched_current_as_h();
    if (as == 0 || utp == 0 || !mem.as_user_range_ok(as, utp, 16)) {
        return (u64)(-1);
    }
    if (clockid == CLOCK_REALTIME_ID) {
        realtime_now_timespec((volatile u64 *)utp, (volatile u64 *)(utp + 8));
        return 0;
    }
    return sys_clock_gettime(clockid, utp);
}

/* gettimeofday(2): UTC wall-clock {tv_sec, tv_usec}; tz is zeroed if given. */
u64 sys_gettimeofday(u64 utv, u64 utz) {
    u64 as = sched_current_as_h();
    u64 sec = 0;
    u64 nsec = 0;
    if (as == 0) {
        return (u64)(-1);
    }
    if (utv != 0) {
        if (!mem.as_user_range_ok(as, utv, 16)) {
            return (u64)(-14);
        }
        realtime_now_timespec(&sec, &nsec);
        *(volatile u64 *)utv = sec;
        *(volatile u64 *)(utv + 8) = nsec / 1000ULL;
    }
    if (utz != 0) {
        if (!mem.as_user_range_ok(as, utz, 8)) {
            return (u64)(-14);
        }
        *(volatile u32 *)utz = 0;
        *(volatile u32 *)(utz + 4) = 0;
    }
    return 0;
}

/* alarm(2) / setitimer(2) / getitimer(2): ITIMER_REAL only. VIRTUAL and
 * PROF are not accounted. The deadline is the boot-relative monotonic clock.
 * alarm is a one-shot and reports the previous remaining time rounded up
 * to a whole second. */
extern u32 sched_itimer_set(u64 interval_ns, u64 value_ns, u64 *prev_ns);
extern void sched_itimer_get(u64 *interval_ns, u64 *remaining_ns);

enum { ITIMER_REAL = 0 };

static u32 timeval_pair_to_ns(i64 sec, i64 usec, u64 *out) {
    if (sec < 0 || usec < 0 || usec >= 1000000) return 0;
    if ((u64)sec > (~0ULL / 1000000000ULL)) return 0;
    *out = (u64)sec * 1000000000ULL + (u64)usec * 1000ULL;
    return 1;
}

static void ns_to_timeval(u64 ns, volatile u64 *sec, volatile u64 *usec) {
    u64 sub;
    *sec = ns / 1000000000ULL;
    sub = ns % 1000000000ULL;
    *usec = sub / 1000ULL;
    if ((sub % 1000ULL) != 0) {
        *usec = *usec + 1;
        if (*usec == 1000000ULL) {
            *sec = *sec + 1;
            *usec = 0;
        }
    }
}

static void write_itimerval(u64 dst, u64 interval_ns, u64 remaining_ns) {
    ns_to_timeval(interval_ns, (volatile u64 *)dst, (volatile u64 *)(dst + 8));
    ns_to_timeval(remaining_ns, (volatile u64 *)(dst + 16), (volatile u64 *)(dst + 24));
}

u64 sys_getitimer(u64 which, u64 ucurr) {
    u64 as = sched_current_as_h();
    u64 interval = 0;
    u64 remaining = 0;
    if (which != ITIMER_REAL) return EINVAL_NEG;
    if (as == 0 || ucurr == 0 || !mem.as_user_range_ok(as, ucurr, 32)) return EINVAL_NEG;
    sched_itimer_get(&interval, &remaining);
    write_itimerval(ucurr, interval, remaining);
    return 0;
}

u64 sys_setitimer(u64 which, u64 unew, u64 uold) {
    u64 as = sched_current_as_h();
    u64 interval = 0;
    u64 value = 0;
    u64 old_interval = 0;
    u64 old_remaining = 0;
    i64 sec;
    i64 usec;
    if (which != ITIMER_REAL) return EINVAL_NEG;
    if (as == 0 || unew == 0 || !mem.as_user_range_ok(as, unew, 32)) return EINVAL_NEG;
    if (uold != 0 && !mem.as_user_range_ok(as, uold, 32)) return EINVAL_NEG;
    sec = *(volatile i64 *)unew;
    usec = *(volatile i64 *)(unew + 8);
    if (!timeval_pair_to_ns(sec, usec, &interval)) return EINVAL_NEG;
    sec = *(volatile i64 *)(unew + 16);
    usec = *(volatile i64 *)(unew + 24);
    if (!timeval_pair_to_ns(sec, usec, &value)) return EINVAL_NEG;
    if (uold != 0) sched_itimer_get(&old_interval, &old_remaining);
    if (!sched_itimer_set(interval, value, 0)) return EINVAL_NEG;
    if (uold != 0) write_itimerval(uold, old_interval, old_remaining);
    return 0;
}

u64 sys_alarm(u64 seconds) {
    u64 prev = 0;
    u64 value;
    u64 sec_out;
    if (seconds > (~0ULL / 1000000000ULL)) return EINVAL_NEG;
    value = seconds * 1000000000ULL;
    if (!sched_itimer_set(0, value, &prev)) return EINVAL_NEG;
    if (prev == 0) return 0;
    sec_out = prev / 1000000000ULL;
    if ((prev % 1000000000ULL) != 0) sec_out = sec_out + 1;
    return sec_out;
}

/* nanosleep(2): relative sleep via 100 Hz ticks + sched_yield (like poll).
 * Writes remaining time to rem on EINTR when rem != NULL. */
u64 sys_nanosleep(u64 ureq, u64 urem) {
    u64 as = sched_current_as_h();
    i64 sec;
    i64 nsec;
    u64 ticks;
    u64 deadline;
    u64 now;
    u64 tsc_deadline_ns = 0;           /* per-call: exact TSC deadline      */
    u32 tsc_deadline_active = 0;
    if (as == 0 || ureq == 0 || !mem.as_user_range_ok(as, ureq, 16)) {
        return (u64)(-1);
    }
    if (urem != 0 && !mem.as_user_range_ok(as, urem, 16)) {
        return (u64)(-1);
    }
    sec = (i64)(*(volatile u64 *)ureq);
    nsec = (i64)(*(volatile u64 *)(ureq + 8));
    if (sec < 0 || nsec < 0 || nsec >= NS_PER_SEC) {
        return EINVAL_NEG;
    }
    if (sec == 0 && nsec == 0) {
        return 0;
    }
    /* Round UP, plus one tick for the unknown phase within the current
     * tick. A positive relative wait must not expire before its request. */
    if ((u64)sec > (~0ULL - 101) / TICKS_PER_SEC) return EINVAL_NEG;
    ticks = (u64)sec * TICKS_PER_SEC
          + ((u64)nsec + NS_PER_TICK - 1) / NS_PER_TICK + 1;
    now = sched_clock_ticks();
    if (ticks > ~0ULL - now) return EINVAL_NEG;
    deadline = now + ticks;
    {
        /* Exact deadline in TSC nanoseconds (calibrated clock): the tick
         * sleep overshoots by up to one tick; the caller then spin-waits
         * the sub-tick remainder, so the total wait is never short and
         * precise to the calibrated TSC. */
        extern u64 tsc_hz(void);
        extern u64 tsc_ns(void);
        if (tsc_hz() != 0) {
            u64 req_ns = (u64)sec * NS_PER_SEC + (u64)nsec;
            u64 start = tsc_ns();
            if (req_ns > ~0ULL - start) return EINVAL_NEG;
            tsc_deadline_ns = start + req_ns;
            tsc_deadline_active = 1;
        } else {
            tsc_deadline_active = 0;
        }
    }
    for (;;) {
        if (tsc_deadline_active) {
            u64 now_ns = tsc_ns();
            if (now_ns >= tsc_deadline_ns) {
                tsc_deadline_active = 0;
                return 0;
            }
            if (urem != 0) {
                /* Exact POSIX remainder on EINTR. */
                volatile u64 *rp = (volatile u64 *)urem;
                u64 rem_ns = tsc_deadline_ns - now_ns;
                rp[0] = rem_ns / NS_PER_SEC;
                rp[1] = rem_ns % NS_PER_SEC;
            }
        }
        now = sched_clock_ticks();
        if (now >= deadline && !tsc_deadline_active) {
            return 0;
        }
        sched_check_signals();
        if (sched_should_eintr_timer()) {
            tsc_deadline_active = 0;
            if (urem != 0) {
                u64 left = deadline - now;
                ticks_to_timespec(left, (volatile u64 *)urem,
                                  (volatile u64 *)(urem + 8));
                /* Phase/round-up slack is not extra requested sleep time. */
                if (*(volatile u64 *)urem > (u64)sec
                    || (*(volatile u64 *)urem == (u64)sec
                        && *(volatile u64 *)(urem + 8) > (u64)nsec)) {
                    *(volatile u64 *)urem = (u64)sec;
                    *(volatile u64 *)(urem + 8) = (u64)nsec;
                }
            }
            return EINTR_NEG;
        }
        (void)sched_sleep_deadline(deadline, tsc_deadline_active ? tsc_deadline_ns : 0);
    }
}

/* ---------------------------------------------------------------------------
 * /proc/self/{status,maps,cmdline,environ} generators (snapshotted on open)
 * ------------------------------------------------------------------------- */

extern u32 sched_current_ppid(void);
extern u32 sched_current_threads(void);
extern u64 sched_cmdline_copy(char *buf, u64 cap);
extern u64 sched_environ_copy(char *buf, u64 cap);
extern u32 sched_pid_visible(u32 pid);
extern u32 sched_pid_ppid(u32 pid);
extern u32 sched_pid_threads(u32 pid);
extern u64 sched_pid_vma_kb(u32 pid);
extern u64 sched_pid_maps(u32 pid, char *buf, u64 cap);
extern char sched_pid_state_char(u32 pid);
extern u64 sched_cmdline_copy_pid(u32 pid, char *buf, u64 cap);
extern u64 sched_environ_copy_pid(u32 pid, char *buf, u64 cap);
extern void sched_set_cmdline(const char *data, u64 n);
extern void sched_set_cmdline_argv(u32 argc, const char *argbuf);
extern void sched_set_cmdline_tcb(u32 tid, const char *data, u64 n);

static u64 proc_put(char *dst, u64 cap, u64 at, const char *s) {
    u64 i = 0;
    while (s[i] != 0) {
        if (at + i >= cap) {
            return at;
        }
        dst[at + i] = s[i];
        i++;
    }
    return at + i;
}

static u64 proc_put_u32(char *dst, u64 cap, u64 at, u32 v) {
    char tmp[16];
    u32 n = 0;
    u32 i;
    if (v == 0) {
        tmp[0] = '0';
        n = 1;
    } else {
        while (v != 0 && n < 15) {
            tmp[n++] = (char)('0' + (v % 10));
            v /= 10;
        }
        /* reverse */
        for (i = 0; i < n / 2; i++) {
            char c = tmp[i];
            tmp[i] = tmp[n - 1 - i];
            tmp[n - 1 - i] = c;
        }
    }
    tmp[n] = 0;
    return proc_put(dst, cap, at, tmp);
}

u64 procfs_gen_status_for(char *buf, u64 cap, u32 pid) {
    char name[64];
    char st[20];
    u64 at = 0;
    u64 cn;
    u64 i;
    u32 slash = 0;
    u64 vmkb;
    u32 show_pid;
    char sch;
    if (buf == 0 || cap == 0) {
        return 0;
    }
    if (pid != 0 && !sched_pid_visible(pid)) {
        return 0;
    }
    show_pid = pid != 0 ? pid : sched_current_pid();
    cn = sched_cmdline_copy_pid(pid, name, 63);
    name[cn < 63 ? cn : 63] = 0;
    for (i = 0; i < cn && name[i] != 0; i++) {
        if (name[i] == '/') {
            slash = (u32)(i + 1);
        }
    }
    sch = pid != 0 ? sched_pid_state_char(pid) : 'R';
    st[0] = sch;
    st[1] = 0;
    at = proc_put(buf, cap, at, "Name:\t");
    at = proc_put(buf, cap, at, name + slash);
    at = proc_put(buf, cap, at, "\nState:\t");
    at = proc_put(buf, cap, at, st);
    if (sch == 'R') {
        at = proc_put(buf, cap, at, " (running)");
    } else if (sch == 'S') {
        at = proc_put(buf, cap, at, " (sleeping)");
    } else if (sch == 'T') {
        at = proc_put(buf, cap, at, " (stopped)");
    } else if (sch == 'Z') {
        at = proc_put(buf, cap, at, " (zombie)");
    }
    at = proc_put(buf, cap, at, "\nPid:\t");
    at = proc_put_u32(buf, cap, at, show_pid);
    at = proc_put(buf, cap, at, "\nPPid:\t");
    at = proc_put_u32(buf, cap, at, pid != 0 ? sched_pid_ppid(pid)
                                            : sched_current_ppid());
    at = proc_put(buf, cap, at, "\nThreads:\t");
    at = proc_put_u32(buf, cap, at, pid != 0 ? sched_pid_threads(pid)
                                            : sched_current_threads());
    vmkb = pid != 0 ? sched_pid_vma_kb(pid)
                     : mem.as_vma_kb_h(sched_current_as_h());
    at = proc_put(buf, cap, at, "\nVmSize:\t");
    at = proc_put_u32(buf, cap, at, (u32)vmkb);
    at = proc_put(buf, cap, at, " kB\n");
    return at;
}

u64 procfs_gen_status(char *buf, u64 cap) {
    return procfs_gen_status_for(buf, cap, 0);
}

u64 procfs_gen_maps_for(char *buf, u64 cap, u32 pid) {
    u64 as_h;
    if (pid != 0 && !sched_pid_visible(pid)) {
        return 0;
    }
    if (pid != 0) return sched_pid_maps(pid, buf, cap);
    as_h = sched_current_as_h();
    return mem.as_format_maps_h(as_h, buf, cap);
}

u64 procfs_gen_maps(char *buf, u64 cap) {
    return procfs_gen_maps_for(buf, cap, 0);
}

u64 procfs_gen_cmdline_for(char *buf, u64 cap, u32 pid) {
    if (pid != 0 && !sched_pid_visible(pid)) {
        return 0;
    }
    return sched_cmdline_copy_pid(pid, buf, cap);
}

u64 procfs_gen_cmdline(char *buf, u64 cap) {
    return procfs_gen_cmdline_for(buf, cap, 0);
}

u64 procfs_gen_environ_for(char *buf, u64 cap, u32 pid) {
    if (pid != 0 && !sched_pid_visible(pid)) {
        return 0;
    }
    return sched_environ_copy_pid(pid, buf, cap);
}

u64 procfs_gen_environ(char *buf, u64 cap) {
    return procfs_gen_environ_for(buf, cap, 0);
}

/* Physical memory from the buddy allocator; kB, no invented cache figures. */
u64 procfs_gen_meminfo(char *buf, u64 cap) {
    u64 at = 0;
    u32 total = (u32)(mem.pmm_total_pages() * 4);
    u32 avail = (u32)(mem.pmm_free_pages_count() * 4);
    u32 used = (u32)(mem.pmm_used_pages() * 4);
    if (buf == 0 || cap == 0) {
        return 0;
    }
    at = proc_put(buf, cap, at, "MemTotal:\t");
    at = proc_put_u32(buf, cap, at, total);
    at = proc_put(buf, cap, at, " kB\nMemFree:\t");
    at = proc_put_u32(buf, cap, at, avail);
    at = proc_put(buf, cap, at, " kB\nMemAvailable:\t");
    at = proc_put_u32(buf, cap, at, avail);
    at = proc_put(buf, cap, at, " kB\nMemUsed:\t");
    at = proc_put_u32(buf, cap, at, used);
    at = proc_put(buf, cap, at, " kB\nSwapTotal:\t");
    at = proc_put_u32(buf, cap, at, (u32)(mem.as_swap_pages_total() * 4));
    at = proc_put(buf, cap, at, " kB\nSwapFree:\t");
    at = proc_put_u32(buf, cap, at,
                      (u32)((mem.as_swap_pages_total() - mem.as_swap_pages_used()) * 4));
    at = proc_put(buf, cap, at, " kB\nHugePages_Total:\t");
    at = proc_put_u32(buf, cap, at, (u32)(mem.pmm_total_pages() / 512));
    at = proc_put(buf, cap, at, "\nNumaNodes:\t");
    at = proc_put_u32(buf, cap, at, mem.pmm_numa_node_count());
    at = proc_put(buf, cap, at, "\nReclaimed:\t");
    at = proc_put_u32(buf, cap, at, (u32)mem.as_reclaimed_total());
    at = proc_put(buf, cap, at, "\nOomKills:\t");
    at = proc_put_u32(buf, cap, at, (u32)mem.as_oom_kills_total());
    at = proc_put(buf, cap, at, "\n");
    return at;
}

