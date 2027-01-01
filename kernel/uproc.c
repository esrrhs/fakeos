package kernel;
import fs;
import mem;
import types;

typedef types.uint8_t  u8;
typedef types.uint16_t u16;
typedef types.uint32_t u32;
typedef types.uint64_t u64;

extern void kprintf(const char *fmt, ...);

/* syscall.c */
extern void syscall_init(void);
extern u64 syscall_count_total(void);

/* sched.c */
extern u32 kthread_create(u64 entry, u64 arg);
extern u32 kthread_create_user(u64 entry_rip, u64 user_rsp, u64 as_h, u32 pid);
extern u32 sched_alloc_pid(void);
extern void sched_yield(void);
extern void sched_park_prepare(u64 chan);
extern void sched_park_abort(void);
extern void sched_timer_arm_ticks(u64 abs_ticks);
extern u32 sched_park_commit(u64 chan, u32 nonrestartable);
extern void sched_wakeup(u64 chan);
extern void kthread_exit(void);
extern u64 sched_clock_ticks(void);
extern void sched_set_cmdline_argv(u32 argc, const char *argbuf);
extern void sched_set_cmdline_tcb(u32 tid, const char *data, u64 n);
extern void sched_set_environ_envp(u32 envc, const char *envbuf);
extern void sched_set_environ_default(void);
extern void sched_set_environ_tcb_default(u32 tid);
extern u64 sched_user_tick_count(void);
extern u64 sched_current_as_h(void);
extern void sched_replace_as(u64 new_as_h);
extern void sched_itimer_disarm(void);

/* sysfile.c */
extern u32 copy_user_path_follow(char *dst, u64 upath, u32 follow);
extern u32 copy_user_cstring(char *dst, u64 uva, u32 maxlen);

/* Embedded userland images live in Ramfs after rootfs_publish(); pid 1 is
 * loaded from /bin/init rather than from a private blob symbol. */

enum {
    /* 8 MiB demand-paged stack near (but below) the signed-32-bit ceiling:
     * fakecc -O0 materializes enum constants through sign-extending 32-bit
     * moves, so a top at exactly 0x80000000 would arrive as a negative-high
     * address. 0x7f800000 stays positive, clears the 1 GiB mmap ceiling and
     * leaves the compiler the deep -O0 frames it needs (Linux soft limit). */
    UPROC_STACK_TOP  = 0x7f800000,       /* user stack top VA          */
    UPROC_STACK_SIZE = 0x01000000,       /* 16 MiB demand-paged RW     */
    UPROC_TEST_CHILDREN = 2,            /* init forks two COW probes  */
    MONITOR_PHASE1_TICKS = 1500,        /* 15 s: COW children deadline  */
    MONITOR_PHASE2_TICKS = 3000,        /* 30 s: shell exit deadline    */

    ELF_MAX_PHDR     = 32,              /* sanity cap on program headers */
    ELF_MAX_SEGSZ    = 0x04000000,      /* 64 MiB per segment           */

    EXEC_MAX_ARGC    = 64,
    EXEC_MAX_ENVC    = 32,              /* envp cap (same slot size)  */
    EXEC_ARG_SLOT    = 256,             /* fixed per-arg/env kernel slot */
    EXEC_PATH_MAX    = 512,
    EXEC_INO_FILE    = 1                /* fs INO_FILE (enum not exported) */
};

static volatile u32 uproc_test_exits;   /* children that exited before sh   */
static volatile u32 uproc_pid1_done;    /* pid 1 (init -> sh) has exited    */
static volatile u32 uproc_done;

void uproc_note_exit(u32 pid, u64 code) {
    (void)code;
    if (pid == 1) {
        uproc_pid1_done = 1;
    } else {
        uproc_test_exits++;
    }
    sched_wakeup((u64)&uproc_pid1_done);
}

/* ---------------------------------------------------------------------------
 * Minimal ELF64 loader: maps every PT_LOAD segment of an image already
 * resident in kernel memory into the supplied fresh address space (RX text,
 * RW data honored from p_flags; page content copied through the HHDM).
 * Returns the entry VA, or 0 on any malformed/unmappable image.
 * ------------------------------------------------------------------------- */

static u64 elf_u64(u64 base, u64 off) {
    u64 *p = (u64 *)(base + off);
    return *p;
}

static u32 elf_u32(u64 base, u64 off) {
    u32 *p = (u32 *)(base + off);
    return *p;
}

static u64 load_elf_into(u64 as_h, u64 blob, u64 size) {
    u8 *id = (u8 *)blob;
    u64 phoff;
    u32 phnum;
    u32 i;

    /* Header bounds and magic. */
    if (size < 64 || id[0] != 0x7F || id[1] != 'E' || id[2] != 'L'
        || id[3] != 'F' || id[4] != 2) {
        return 0;
    }

    phoff = elf_u64(blob, 32);
    phnum = elf_u32(blob, 56) & 0xFFFF;
    if (phnum == 0 || phnum > ELF_MAX_PHDR) {
        return 0;
    }
    /* The whole program-header table must lie inside the image. */
    if (phoff + (u64)phnum * 56 < phoff
        || phoff + (u64)phnum * 56 > size) {
        return 0;
    }
    for (i = 0; i < phnum; i++) {
        u64 ph = blob + phoff + i * 56;
        u32 flags;
        u64 off;
        u64 vaddr;
        u64 filesz;
        u64 memsz;
        u32 prot;
        if (elf_u32(ph, 0) != 1) {      /* PT_LOAD only */
            continue;
        }
        flags = elf_u32(ph, 4);         /* PF_X=1 PF_W=2 PF_R=4 */
        if (mem.as_get_wx_strict() != 0 && (flags & 2) && (flags & 1)) {
            return 0;
        }
        off = elf_u64(ph, 8);
        vaddr = elf_u64(ph, 16);
        {
            u16 etype = (u16)(elf_u32(blob, 16) & 0xFFFFu);
            if (etype == 3 && vaddr < 0x80000000ULL) {
                u64 base = mem.as_pie_base_h(as_h);
                if (vaddr >= 0x400000ULL) {
                    vaddr = base + (vaddr - 0x400000ULL);
                } else {
                    vaddr = base + vaddr;
                }
            }
        }
        filesz = elf_u64(ph, 32);
        memsz = elf_u64(ph, 40);
        /* Reject malformed segments before any mapping or copy: file bytes
         * must live inside the image, memsz covers filesz, and sizes stay
         * bounded. (VA/off page offsets need not match: the preload path
         * copies bytes by linear offset, not via file-offset mmap.) */
        if (filesz > memsz || memsz == 0 || memsz > ELF_MAX_SEGSZ) {
            return 0;
        }
        if (off + filesz < off || off + filesz > size) {
            return 0;
        }
        if (vaddr + memsz < vaddr || vaddr + memsz > 0x0000800000000000ULL) {
            return 0;                  /* non-canonical / wrap (PIE may sit >2 GiB) */
        }
        if (vaddr < 0x10000ULL) {
            return 0;                  /* null-page / low-VA guard */
        }
        prot = 1;                       /* PROT_READ */
        if (flags & 2) {
            prot = prot | 2;
        }
        if (flags & 1) {
            prot = prot | 4;
        }
        if (!mem.as_map_preload(as_h, vaddr, memsz, prot, blob + off, filesz)) {
            return 0;
        }
    }
    {
        u64 entry = elf_u64(blob, 24);
        u16 etype = (u16)(elf_u32(blob, 16) & 0xFFFFu);
        if (etype == 3) {
            u64 base = mem.as_pie_base_h(as_h);
            if (entry >= 0x400000ULL) {
                entry = base + (entry - 0x400000ULL);
            } else {
                entry = base + entry;
            }
        }
        return entry;
    }
}

/* ---------------------------------------------------------------------------
 * SysV initial user stack, built top-down in the (not necessarily active) new
 * address space via HHDM writes:
 *
 *   RSP -> argc
 *          argv[0] .. argv[argc-1]
 *          NULL            (argv terminator)
 *          envp[0] .. envp[envc-1]
 *          NULL            (envp terminator)
 *
 * Strings live above the pointer block. RSP is 16-byte aligned at _start.
 * argv/envp strings arrive in flat kernel buffers of fixed EXEC_ARG_SLOT slots.
 * ------------------------------------------------------------------------- */

static u64 build_user_stack(u64 as_h, u32 argc, const char *argbuf,
                            u32 envc, const char *envbuf) {
    u64 sp = UPROC_STACK_TOP;
    u64 argptr[EXEC_MAX_ARGC];
    u64 envptr[EXEC_MAX_ENVC];
    u64 block[EXEC_MAX_ARGC + EXEC_MAX_ENVC + 3];
    u64 total;
    u32 i;

    for (i = 0; i < argc; i++) {
        const char *s = argbuf + (u64)i * EXEC_ARG_SLOT;
        u32 n = 0;
        while (s[n] != 0 && n < EXEC_ARG_SLOT - 1) {
            n++;
        }
        sp -= (n + 1);
        if (!mem.as_copy_in_h(as_h, sp, s, n + 1)) {
            return 0;
        }
        argptr[i] = sp;
    }
    for (i = 0; i < envc; i++) {
        const char *s = envbuf + (u64)i * EXEC_ARG_SLOT;
        u32 n = 0;
        while (s[n] != 0 && n < EXEC_ARG_SLOT - 1) {
            n++;
        }
        sp -= (n + 1);
        if (!mem.as_copy_in_h(as_h, sp, s, n + 1)) {
            return 0;
        }
        envptr[i] = sp;
    }

    total = 8 * ((u64)argc + (u64)envc + 3);
    sp &= ~15ULL;
    if ((sp - total) & 15) {
        sp -= 8;
    }
    sp -= total;

    block[0] = argc;
    for (i = 0; i < argc; i++) {
        block[1 + i] = argptr[i];
    }
    block[1 + argc] = 0;
    for (i = 0; i < envc; i++) {
        block[2 + argc + i] = envptr[i];
    }
    block[2 + argc + envc] = 0;
    if (!mem.as_copy_in_h(as_h, sp, (const char *)block, total)) {
        return 0;
    }
    return sp;
}

/* Build a complete runnable user image in a fresh address space: ELF segments
 * + demand-paged stack VMA + argv frame. Returns 1 on success and fills the
 * entry VA, initial RSP and address-space handle. */
u32 proc_build_image(u64 kbuf, u64 size, u32 argc, const char *argbuf,
                     u32 envc, const char *envbuf,
                     u64 *out_entry, u64 *out_sp, u64 *out_as_h) {
    u64 as_h = mem.as_create();
    u64 entry;
    u64 sp;
    if (as_h == 0) {
        return 0;
    }
    entry = load_elf_into(as_h, kbuf, size);
    if (entry == 0) {
        mem.as_destroy_h(as_h);
        return 0;
    }
    if (!mem.as_map_anon_h(as_h, UPROC_STACK_TOP - UPROC_STACK_SIZE,
                           UPROC_STACK_SIZE, 1 | 2)) {
        mem.as_destroy_h(as_h);
        return 0;
    }
    if (!mem.as_stack_guard_h(as_h, UPROC_STACK_TOP - UPROC_STACK_SIZE,
                              UPROC_STACK_SIZE)) {
        mem.as_destroy_h(as_h);
        return 0;
    }
    sp = build_user_stack(as_h, argc, argbuf, envc, envbuf);
    if (sp == 0) {
        mem.as_destroy_h(as_h);
        return 0;
    }
    *out_entry = entry;
    *out_sp = sp;
    *out_as_h = as_h;
    return 1;
}

/* ---------------------------------------------------------------------------
 * execve(): stop-and-replace the current process image. pid, ppid,
 * descriptors and cwd stay. Sibling tasks are cancelled only after the new
 * image has been built; the caller then waits until it is the sole address-
 * space member. On success this returns 0 into the NEW image (the syscall
 * frame's user RIP/RSP are rewritten). A failed lookup or a peer that does
 * not reach a cancellation point leaves the old image intact.
 * ------------------------------------------------------------------------- */

/* Binary-compatible mirror of the 128-byte frame in arch/x86_64/sysentry.asm
 * (offset 104 = user RIP/RCX slot, 120 = user RSP pad slot). */
struct exec_frame {
    u64 rax;
    u64 r9;
    u64 r8;
    u64 r10;
    u64 rdx;
    u64 rsi;
    u64 rdi;
    u64 r15;
    u64 r14;
    u64 r13;
    u64 r12;
    u64 rbp;
    u64 rbx;
    u64 rip;
    u64 rflags;
    u64 usersp;
};

/* Read one user u64 with exact 8-byte range validation (covers wrap-around
 * and a crossing of the VMA end from a deliberately misaligned slot). */
static u32 read_user_u64(u64 as, u64 uva, u64 *out) {
    if (!mem.as_user_range_ok(as, uva, 8)) {
        return 0;
    }
    *out = *(volatile u64 *)uva;
    return 1;
}

extern u32 sched_exec_quiesce(void);
static u64 execve_exclusive(u64 path_u, u64 argv_u, u64 envp_u, u64 frame_p) {
    char path[EXEC_PATH_MAX];
    char *argbuf = 0;
    char *envbuf = 0;
    u32 argc = 0;
    u32 envc = 0;
    u64 as;
    u32 ino;
    u64 kva;
    u64 size;
    u64 entry;
    u64 sp;
    u64 new_as;
    u64 old_as;
    struct exec_frame *f;
    u32 i;
    u64 err_rc = (u64)(-1);

    as = sched_current_as_h();
    if (as == 0 || frame_p == 0 || argv_u == 0 || !copy_user_path_follow(path, path_u, 1)) {
        return (u64)(-1);
    }

    argbuf = (char *)mem.kmalloc((u64)EXEC_MAX_ARGC * EXEC_ARG_SLOT);
    envbuf = (char *)mem.kmalloc((u64)EXEC_MAX_ENVC * EXEC_ARG_SLOT);
    if (argbuf == 0 || envbuf == 0) {
        if (argbuf != 0) mem.kfree(argbuf);
        if (envbuf != 0) mem.kfree(envbuf);
        return (u64)(-1);
    }

    /* Parse argv: up to EXEC_MAX_ARGC pointers, each string <= EXEC_ARG_SLOT-1 chars. */
    for (i = 0; i <= EXEC_MAX_ARGC; i++) {
        u64 slot_uva = argv_u + (u64)i * 8;
        u64 p = 0;
        char *dst;
        if (slot_uva < argv_u || !read_user_u64(as, slot_uva, &p)) {
            goto fail;
        }
        if (p == 0) {
            break;
        }
        if (i == EXEC_MAX_ARGC) {
            goto fail;
        }
        dst = argbuf + (u64)argc * EXEC_ARG_SLOT;
        if (!copy_user_cstring(dst, p, EXEC_ARG_SLOT - 1)) {
            goto fail;
        }
        argc++;
    }

    /* Parse envp the same way as argv (NULL or empty => envc=0). */
    if (envp_u != 0) {
        for (i = 0; i <= EXEC_MAX_ENVC; i++) {
            u64 slot_uva = envp_u + (u64)i * 8;
            u64 p = 0;
            char *dst;
            if (slot_uva < envp_u || !read_user_u64(as, slot_uva, &p)) {
                goto fail;
            }
            if (p == 0) {
                break;
            }
            if (i == EXEC_MAX_ENVC) {
                goto fail;
            }
            dst = envbuf + (u64)envc * EXEC_ARG_SLOT;
            if (!copy_user_cstring(dst, p, EXEC_ARG_SLOT - 1)) {
                goto fail;
            }
            envc++;
        }
    }

    ino = fs.fs_lookup(path);
    if (fs.fs_ino_kind(ino) != EXEC_INO_FILE) {
        goto fail;
    }
    kva = fs.fs_ino_data(ino);
    size = fs.fs_ino_size(ino);
    if (kva == 0 || size == 0) {
        goto fail;
    }

    if (!proc_build_image(kva, size, argc, argbuf, envc, envbuf,
                          &entry, &sp, &new_as)) {
        goto fail;
    }
    /* Peers still run the old image until this returns. A timeout
     * destroys the unmapped new image and clears their cancel flags. */
    if (!sched_exec_quiesce()) {
        mem.as_destroy_h(new_as);
        err_rc = (u64)-16;
        goto fail;
    }
    sched_set_cmdline_argv(argc, argbuf);
    if (envc == 0) {
        /* Preserve FAKECC_PKG for kbuild/fakecc when callers pass NULL. */
        sched_set_environ_default();
    } else {
        sched_set_environ_envp(envc, envbuf);
    }
    mem.kfree(argbuf);
    mem.kfree(envbuf);

    /* Commit: switch TCB + CR3 to the new space, then drop the old one. Kernel
     * stacks and this frame live in the shared higher half and survive. */
    old_as = as;
    sched_itimer_disarm();
    sched_replace_as(new_as);
    if (old_as != 0) {
        mem.as_release_h(old_as);
    }

    f = (struct exec_frame *)frame_p;
    f->rip = entry;
    f->usersp = sp;
    return 0;                          /* epilogue returns RAX into new image */
fail:
    mem.kfree(argbuf);
    mem.kfree(envbuf);
    return err_rc;
}

extern u32 sched_process_image_begin(void);
extern void sched_process_image_end(void);
extern u32 sched_exec_quiesce(void);
extern u32 sched_exec_begin(void);
u64 sys_execve(u64 path_u,u64 argv_u,u64 envp_u,u64 frame_p) {
    u64 rc;
    if(!sched_exec_begin())return (u64)-16;
    rc=execve_exclusive(path_u,argv_u,envp_u,frame_p);
    sched_process_image_end();return rc;
}

/* ---------------------------------------------------------------------------
 * Kernel-side monitor, two phases:
 *   1. wait for init's two COW test children -> print stage-3 results
 *   2. wait for pid 1 (init execve'd into sh) to exit, or a 30 s interactive
 *      grace period -> release kmain for the final banner
 * ------------------------------------------------------------------------- */

static void uproc_monitor(u64 arg) {
    u64 start_ticks = (u64)arg;

    while (uproc_test_exits < UPROC_TEST_CHILDREN
           && sched_clock_ticks() < start_ticks + MONITOR_PHASE1_TICKS) {
        sched_park_prepare((u64)&uproc_pid1_done);
        if (uproc_test_exits >= UPROC_TEST_CHILDREN
            || sched_clock_ticks() >= start_ticks + MONITOR_PHASE1_TICKS) {
            sched_park_abort();
            break;
        }
        sched_timer_arm_ticks(start_ticks + MONITOR_PHASE1_TICKS);
        (void)sched_park_commit((u64)&uproc_pid1_done, 0);
    }

    kprintf("\n[UPROC] Monitor: %u COW test children exited\n",
            (u64)uproc_test_exits);
    kprintf("      SYSCALLs served: %u, ring-3 timer ticks: %u\n",
            syscall_count_total(), sched_user_tick_count());

    if (uproc_test_exits >= UPROC_TEST_CHILDREN) {
        kprintf("      [PASS] Ring-3 entry: pid 1 ran via IRET trampoline and execved /bin/sh\n");
        kprintf("      [PASS] SYSCALL/SYSRET: file/process/memory/dir syscalls served (%u calls)\n",
                syscall_count_total());
        kprintf("      [PASS] COW fork across user processes: %u test children forked and reaped\n",
                (u64)UPROC_TEST_CHILDREN);
    } else {
        kprintf("      [FAIL] COW test children did not all exit before the deadline\n");
    }
    if (sched_user_tick_count() > 0) {
        kprintf("      [PASS] Timer preemption of ring-3 threads (%u user-mode ticks)\n",
                sched_user_tick_count());
    } else {
        kprintf("      [FAIL] no APIC timer tick ever interrupted ring 3\n");
    }

    /* Phase 2: under the automated test the shell exits on `exit N`; in a
     * manual session the timeout simply releases kmain while the shell keeps
     * running on its own thread. */
    while (!uproc_pid1_done
           && sched_clock_ticks() < start_ticks + MONITOR_PHASE2_TICKS) {
        sched_park_prepare((u64)&uproc_pid1_done);
        if (uproc_pid1_done
            || sched_clock_ticks() >= start_ticks + MONITOR_PHASE2_TICKS) {
            sched_park_abort();
            break;
        }
        sched_timer_arm_ticks(start_ticks + MONITOR_PHASE2_TICKS);
        (void)sched_park_commit((u64)&uproc_pid1_done, 0);
    }
    if (uproc_pid1_done) {
        kprintf("[UPROC] pid 1 (init -> /bin/sh) exited cleanly\n");
    } else {
        kprintf("[UPROC] interactive shell still running after 30 s monitor window\n");
    }

    uproc_done = 1;
    kthread_exit();
}

void uproc_selftest(void) {
    /* argv[0] presented to pid 1 ("/bin/init"), in a fixed 128-byte slot. */
    static char init_argbuf[EXEC_ARG_SLOT] = {
        '/', 'b', 'i', 'n', '/', 'i', 'n', 'i', 't', 0
    };
    u64 entry = 0;
    u64 user_rsp = 0;
    u64 as_h = 0;
    u32 ino;
    u64 kva;
    u64 size;
    u32 pid;

    kprintf("\n[UPROC] Ring-3 User Processes + SYSCALL/SYSRET Online:\n");
    kprintf("      MSR STAR/LSTAR/SFMASK + EFER.SCE programmed, GDT SYSRET-compatible\n");
    kprintf("      Per-process PML4 (kernel slots shared), demand-paged user stack\n");

    syscall_init();
    uproc_test_exits = 0;
    uproc_pid1_done = 0;
    uproc_done = 0;

    /* pid 1 is loaded out of Ramfs (/bin/init, published from the incbin
     * rootfs) exactly like any later execve image. */
    ino = fs.fs_lookup("/bin/init");
    kva = fs.fs_ino_data(ino);
    size = fs.fs_ino_size(ino);
    if (fs.fs_ino_kind(ino) != EXEC_INO_FILE
        || !proc_build_image(kva, size, 1, init_argbuf, 0, 0,
                                &entry, &user_rsp, &as_h)) {
        kprintf("      [FAIL] could not load /bin/init from Ramfs\n");
        uproc_done = 1;
        return;
    }

    pid = sched_alloc_pid();
    {
        u32 slot = kthread_create_user(entry, user_rsp, as_h, pid);
        if (slot == 0xFFFFFFFF) {
            kprintf("      [FAIL] could not create pid 1\n");
            mem.as_destroy_h(as_h);
            uproc_done = 1;
            return;
        }
        sched_set_cmdline_tcb(slot, init_argbuf, 9);
        sched_set_environ_tcb_default(slot);
    }
    kprintf("      Started pid %u from /bin/init (entry %p, stack top %p)\n",
            (u64)pid, entry, (u64)UPROC_STACK_TOP);

    if (kthread_create((u64)(&uproc_monitor), sched_clock_ticks()) == 0xFFFFFFFF) {
        kprintf("      [FAIL] could not create monitor thread\n");
        uproc_done = 1;
        return;
    }

    /* kmain (slot 0) yields until the monitor reports completion. */
    while (!uproc_done) {
        sched_yield();
    }
}

/* Parse user path + argv + envp and build a fresh runnable ELF address space
 * without touching the caller's address space (supports both Ramfs & Ext2).
 * All inputs/outputs pass via one struct pointer (<=4 args fakecc rule). */
struct uproc_spawn_img {
    u64 path_u;
    u64 argv_u;
    u64 envp_u;
    u64 out_entry;
    u64 out_sp;
    u64 out_as_h;
    char cmdline[128];
    u32 cmdline_len;
    char environ[256];
    u32 environ_len;
};

u32 uproc_prepare_spawn_image(struct uproc_spawn_img *img) {
    char path[EXEC_PATH_MAX];
    char *argbuf = 0;
    char *envbuf = 0;
    u32 argc = 0;
    u32 envc = 0;
    u64 as;
    u32 i;
    u32 ok = 0;

    if (img == 0) return 0;
    as = sched_current_as_h();
    if (as == 0 || !copy_user_path_follow(path, img->path_u, 1)) {
        return 0;
    }
    argbuf = (char *)mem.kmalloc((u64)EXEC_MAX_ARGC * EXEC_ARG_SLOT);
    envbuf = (char *)mem.kmalloc((u64)EXEC_MAX_ENVC * EXEC_ARG_SLOT);
    if (argbuf == 0 || envbuf == 0) {
        if (argbuf != 0) mem.kfree(argbuf);
        if (envbuf != 0) mem.kfree(envbuf);
        return 0;
    }

    if (img->argv_u == 0) {
        char *dst = argbuf;
        u32 k = 0;
        while (path[k] != 0 && k < EXEC_ARG_SLOT - 1) {
            dst[k] = path[k];
            k = k + 1;
        }
        dst[k] = 0;
        argc = 1;
    } else {
        for (i = 0; i <= EXEC_MAX_ARGC; i++) {
            u64 slot_uva = img->argv_u + (u64)i * 8;
            u64 p = 0;
            char *dst;
            if (slot_uva < img->argv_u || !read_user_u64(as, slot_uva, &p)) {
                goto spawn_fail;
            }
            if (p == 0) break;
            if (i == EXEC_MAX_ARGC) goto spawn_fail;
            dst = argbuf + (u64)argc * EXEC_ARG_SLOT;
            if (!copy_user_cstring(dst, p, EXEC_ARG_SLOT - 1)) goto spawn_fail;
            argc = argc + 1;
        }
    }

    if (img->envp_u != 0) {
        for (i = 0; i <= EXEC_MAX_ENVC; i++) {
            u64 slot_uva = img->envp_u + (u64)i * 8;
            u64 p = 0;
            char *dst;
            if (slot_uva < img->envp_u || !read_user_u64(as, slot_uva, &p)) {
                goto spawn_fail;
            }
            if (p == 0) break;
            if (i == EXEC_MAX_ENVC) goto spawn_fail;
            dst = envbuf + (u64)envc * EXEC_ARG_SLOT;
            if (!copy_user_cstring(dst, p, EXEC_ARG_SLOT - 1)) goto spawn_fail;
            envc = envc + 1;
        }
    }

    if (fs.ext2_is_mnt_path(path)) {
        u32 ino = 0;
        u32 mode = 0;
        u64 fsz = 0;
        u32 nlink = 0;
        u32 fh;
        void *kbuf;
        if (!fs.ext2_mounted()
            || !fs.ext2_stat_path(path, &ino, &mode, &fsz, &nlink)) {
            goto spawn_fail;
        }
        if ((mode & 0xF000) != 0x8000 || fsz == 0 || fsz > 16777216ULL) {
            goto spawn_fail;
        }
        fh = fs.ext2_open_mode(path, 0, 0);
        if (fh == 0) goto spawn_fail;
        kbuf = mem.kmalloc(fsz);
        if (kbuf == 0) {
            fs.ext2_close(fh);
            goto spawn_fail;
        }
        if (fs.ext2_read(fh, (char *)kbuf, fsz) == fsz) {
            ok = proc_build_image((u64)kbuf, fsz, argc, argbuf, envc, envbuf,
                                  &img->out_entry, &img->out_sp, &img->out_as_h);
        }
        mem.kfree(kbuf);
        fs.ext2_close(fh);
    } else {
        u32 ino = fs.fs_lookup(path);
        u64 kva;
        u64 fsz;
        if (fs.fs_ino_kind(ino) != EXEC_INO_FILE) goto spawn_fail;
        kva = fs.fs_ino_data(ino);
        fsz = fs.fs_ino_size(ino);
        if (kva == 0 || fsz == 0) goto spawn_fail;
        ok = proc_build_image(kva, fsz, argc, argbuf, envc, envbuf,
                              &img->out_entry, &img->out_sp, &img->out_as_h);
    }
    if (!ok) goto spawn_fail;

    /* Format cmdline & environ snapshots for the new process_owner. */
    {
        u32 at = 0;
        for (i = 0; i < argc && at < 127; i++) {
            const char *s = argbuf + (u64)i * EXEC_ARG_SLOT;
            u32 k = 0;
            while (s[k] != 0 && at < 127) {
                img->cmdline[at] = s[k];
                at = at + 1;
                k = k + 1;
            }
            if (i + 1 < argc && at < 127) {
                img->cmdline[at] = 0;
                at = at + 1;
            }
        }
        img->cmdline[at] = 0;
        img->cmdline_len = at;
    }
    if (envc == 0) {
        static const char defenv[] = {
            'F','A','K','E','C','C','_','P','K','G','=','/','s','r','c', 0,
            'F','A','K','E','C','C','_','R','T','C','A','C','H','E','=','0'
        };
        for (i = 0; i < 32; i++) img->environ[i] = defenv[i];
        img->environ[32] = 0;
        img->environ_len = 32;
    } else {
        u32 at = 0;
        for (i = 0; i < envc && at < 255; i++) {
            const char *s = envbuf + (u64)i * EXEC_ARG_SLOT;
            u32 k = 0;
            while (s[k] != 0 && at < 255) {
                img->environ[at] = s[k];
                at = at + 1;
                k = k + 1;
            }
            if (i + 1 < envc && at < 255) {
                img->environ[at] = 0;
                at = at + 1;
            }
        }
        img->environ[at] = 0;
        img->environ_len = at;
    }
    mem.kfree(argbuf);
    mem.kfree(envbuf);
    return 1;
spawn_fail:
    mem.kfree(argbuf);
    mem.kfree(envbuf);
    return 0;
}

/* Internal boot regression child builder. Arm before publication; all argv is
 * copied into its new isolated image, no debug userspace syscall/capability. */
u32 uproc_wait_probe_spawn(u32 pid,u32 mode) {
    char args[3*EXEC_ARG_SLOT];u32 i,ino;u64 entry=0,sp=0,as=0;
    static char path[]="/bin/init";static char option[]="--park-probe";
    for(i=0;i<3*EXEC_ARG_SLOT;i++)args[i]=0;
    for(i=0;path[i];i++)args[i]=path[i];
    for(i=0;option[i];i++)args[EXEC_ARG_SLOT+i]=option[i];
    args[2*EXEC_ARG_SLOT]=(char)('0'+mode);
    ino=fs.fs_lookup(path);
    if(!proc_build_image(fs.fs_ino_data(ino),fs.fs_ino_size(ino),3,args,0,0,&entry,&sp,&as))return 0;
    if(kthread_create_user(entry,sp,as,pid)==0xFFFFFFFF){mem.as_destroy_h(as);return 0;}
    return 1;
}
