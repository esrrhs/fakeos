/* ============================================================================
 * flrt_os - Userspace / Host Syscall Bridge for Fakelua Binaries (incl. flc)
 *
 * Uses raw Linux/fakeos x86-64 syscalls via fakecc's builtin `__syscall(...)`,
 * so the EXACT same static ELF binary runs on BOTH the Linux host AND inside
 * fakeos Ring-3 (/bin/flc, /bin/sh, /bin/kbuild, /bin/ldfake, coreutils).
 * ========================================================================== */
package flrt_os;
import flrt;

typedef unsigned char      u8;
typedef unsigned int       u32;
typedef unsigned long long u64;
typedef signed long long   i64;
typedef signed int         i32;

typedef flrt.fl_cvar_t    fl_cvar_t;
typedef flrt.fl_str_t     fl_str_t;
typedef flrt.fl_table_t   fl_table_t;
typedef flrt.fl_ctx_t     fl_ctx_t;

enum {
    SYS_READ       = 0,
    SYS_WRITE      = 1,
    SYS_OPEN       = 2,
    SYS_CLOSE      = 3,
    SYS_LSEEK      = 8,
    SYS_MMAP       = 9,
    SYS_EXIT       = 60,
    SYS_EXIT_GROUP = 231,

    O_RDONLY       = 0,
    O_WRONLY_CREAT = 577, /* O_WRONLY(1) | O_CREAT(0x40) | O_TRUNC(0x200) */

    USER_ARENA_MMAP_BYTES = 16777216 /* 16 MiB demand-paged contiguous arena */
};

static i32      saved_argc;
static char   **saved_argv;
static fl_ctx_t user_ctx;
static i32      user_ctx_ready;

static i64 raw_write_all(i64 fd, const char *buf, i64 len) {
    i64 off = 0;
    while (off < len) {
        i64 r = __syscall(SYS_WRITE, fd, (i64)(buf + off), len - off);
        if (r <= 0) {
            return -1;
        }
        off += r;
    }
    return off;
}

static void user_panic_handler(const char *msg) {
    const char *pre = "fakelua panic: ";
    i64         n   = 0;
    raw_write_all(2, pre, 15);
    if (msg) {
        while (msg[n] != 0) {
            n++;
        }
        raw_write_all(2, msg, n);
    }
    raw_write_all(2, "\n", 1);
    __syscall(SYS_EXIT_GROUP, 1);
    __syscall(SYS_EXIT, 1);
    for (;;) {
    }
}

static fl_ctx_t *get_user_ctx(void) {
    return &user_ctx;
}

static u64 user_arena_grow(fl_ctx_t *ctx, u64 min_bytes) {
    u64 chunk = USER_ARENA_MMAP_BYTES;
    i64 va;
    while (chunk < min_bytes + 64ULL) {
        chunk *= 2ULL;
    }
    va = __syscall(SYS_MMAP, 0, (i64)chunk, 3, 0x22, -1, 0);
    if (va <= 0 || (u64)va >= 0xFFFFFFFFFFFFF000ULL) {
        return 0;
    }
    ctx->arena_curr = ((u64)va + 7ULL) & ~7ULL;
    ctx->arena_end  = ((u64)va + chunk) & ~7ULL;
    if (ctx->arena_curr + min_bytes > ctx->arena_end) {
        return 0;
    }
    {
        u64 p = ctx->arena_curr;
        ctx->arena_curr = p + min_bytes;
        return p;
    }
}

void flos_runtime_init(i32 argc, char **argv) {
    i64 va;
    saved_argc = argc;
    saved_argv = argv;
    flrt.fl_panic_hook      = &user_panic_handler;
    flrt.fl_arena_grow_hook = &user_arena_grow;

    if (!user_ctx_ready) {
        /* PROT_READ|PROT_WRITE=3, MAP_PRIVATE|MAP_ANONYMOUS=0x22, fd=-1 */
        va = __syscall(SYS_MMAP, 0, USER_ARENA_MMAP_BYTES, 3, 0x22, -1, 0);
        if (va > 0 && (u64)va < 0xFFFFFFFFFFFFF000ULL) {
            flrt.fl_ctx_init(&user_ctx, (u64)va, USER_ARENA_MMAP_BYTES);
            flrt.fl_ctx_current_hook = &get_user_ctx;
            user_ctx_ready = 1;
        }
    }
}

void flos_exit(fl_cvar_t code_v) {
    i64 code = 0;
    code_v = flrt.fl_first(code_v);
    if (flrt.fl_is_int(code_v)) {
        code = flrt.fl_unbox_int(code_v);
    }
    __syscall(SYS_EXIT_GROUP, code);
    __syscall(SYS_EXIT, code);
    for (;;) {
    }
}

fl_cvar_t flos_args(void) {
    fl_table_t *t = flrt.fl_tbl_new(saved_argc > 1 ? saved_argc - 1 : 0, 0);
    i32         i;
    for (i = 1; i < saved_argc; i++) {
        flrt.fl_tbl_set_int(t, (i64)i, flrt.fl_box_str(flrt.fl_str_cstr(saved_argv[i])));
    }
    if (saved_argc > 0 && saved_argv[0]) {
        flrt.fl_tbl_set_int(t, 0, flrt.fl_box_str(flrt.fl_str_cstr(saved_argv[0])));
    }
    return flrt.fl_box_table(t);
}

void flos_write_fd(i64 fd, fl_cvar_t val) {
    fl_str_t *s = flrt.fl_cvar_to_str(val);
    raw_write_all(fd, flrt.fl_str_data(s), flrt.fl_str_len(s));
}

fl_cvar_t flos_print(fl_cvar_t *args, i32 nargs) {
    i32 i;
    for (i = 0; i < nargs; i++) {
        if (i > 0) {
            raw_write_all(1, "\t", 1);
        }
        flos_write_fd(1, args[i]);
    }
    raw_write_all(1, "\n", 1);
    return flrt.fl_nil();
}

fl_cvar_t flos_io_write(fl_cvar_t s) {
    flos_write_fd(1, s);
    return flrt.fl_box_bool(1);
}

fl_cvar_t flos_io_ewrite(fl_cvar_t s) {
    flos_write_fd(2, s);
    return flrt.fl_box_bool(1);
}

/* Read entire file into an immutable fl_str (returns nil on failure). */
fl_cvar_t flos_read_file(fl_cvar_t path_v) {
    fl_str_t *ps = flrt.fl_unbox_str(path_v);
    i64       fd = __syscall(SYS_OPEN, (i64)flrt.fl_str_data(ps), O_RDONLY, 0);
    u64       mark;
    i64       cap = 4096;
    u8       *buf;
    i64       len = 0;
    fl_str_t *out;

    if (fd < 0) {
        return flrt.fl_nil();
    }
    mark = flrt.fl_mark();
    buf  = (u8 *)flrt.fl_alloc((u64)cap);
    for (;;) {
        i64 r;
        if (len == cap) {
            i64 new_cap = cap * 2;
            u8 *nb      = (u8 *)flrt.fl_alloc((u64)new_cap);
            flrt.fl_memcpy((u64)nb, (u64)buf, (u64)len);
            buf = nb;
            cap = new_cap;
        }
        r = __syscall(SYS_READ, fd, (i64)(buf + len), cap - len);
        if (r < 0) {
            __syscall(SYS_CLOSE, fd);
            flrt.fl_release(mark);
            return flrt.fl_nil();
        }
        if (r == 0) {
            break;
        }
        len += r;
    }
    __syscall(SYS_CLOSE, fd);
    /* Copy result cleanly if scratch reallocated; otherwise compact. */
    out = flrt.fl_str_new((const char *)buf, len);
    return flrt.fl_box_str(out);
}

fl_cvar_t flos_write_file(fl_cvar_t path_v, fl_cvar_t content_v) {
    fl_str_t *ps = flrt.fl_unbox_str(path_v);
    fl_str_t *cs = flrt.fl_unbox_str(content_v);
    i64            fd = __syscall(SYS_OPEN, (i64)flrt.fl_str_data(ps), O_WRONLY_CREAT, 420 /* 0644 */);
    i64            ok;
    if (fd < 0) {
        return flrt.fl_box_bool(0);
    }
    ok = raw_write_all(fd, flrt.fl_str_data(cs), flrt.fl_str_len(cs));
    __syscall(SYS_CLOSE, fd);
    return flrt.fl_box_bool(ok >= 0 ? 1 : 0);
}
