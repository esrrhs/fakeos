/* ============================================================================
 * flrt - Bare-Metal Freestanding Micro-Runtime for Fakelua-OS
 *
 * Pure fakecc package (zero #include, zero #define, zero SSE/FPU instructions).
 * Uses a compact 64-bit 8-byte Tag-Boxed `fl_cvar_t` (`typedef u64 fl_cvar_t`):
 *   tag (v & 7):
 *     0 (000) : NIL (v == 0)
 *     1 (001) : SMALL_INT (61-bit signed int in bits 63..3)
 *     2 (010) : BOXED_INT (8-byte aligned i64* for full 64-bit int range)
 *     3 (011) : BOOL      (3 = false, 11 = true)
 *     4 (100) : STR       (8-byte aligned fl_str_t*)
 *     5 (101) : TABLE     (8-byte aligned fl_table_t*)
 *     6 (110) : CLOSURE   (8-byte aligned fl_closure_t*)
 *     7 (111) : MULTI     (8-byte aligned fl_multi_t*)
 * ========================================================================== */
package flrt;

typedef unsigned char      u8;
typedef signed char        i8;
typedef unsigned short     u16;
typedef signed short       i16;
typedef unsigned int       u32;
typedef signed int         i32;
typedef unsigned long long u64;
typedef signed long long   i64;

typedef u64 fl_cvar_t;

extern int  fl_setjmp(u64 *jb);
extern void fl_longjmp(u64 *jb, i64 val);

enum {
    FL_TAG_NIL     = 0,
    FL_TAG_SINT    = 1,
    FL_TAG_BINT    = 2,
    FL_TAG_BOOL    = 3,
    FL_TAG_STR     = 4,
    FL_TAG_TABLE   = 5,
    FL_TAG_CLOSURE = 6,
    FL_TAG_MULTI   = 7,

    FL_BOOT_ARENA_BYTES = 262144, /* 256 KiB static BSP / default arena */
    FL_IRQ_CPUS         = 8,
    FL_IRQ_ARENA_BYTES  = 16384   /* 16 KiB per-CPU IRQ arena */
};

/* First field `hdr` is u64 (low 32 bits = len, high 32 bits = FNV-1a hash),
 * guaranteeing 8-byte alignment for both heap and static .rodata strings! */
struct fl_str {
    u64 hdr;
    /* Followed inline by (len + 1) bytes (NUL-terminated) at offset 8. */
};

struct fl_kv {
    fl_cvar_t key;
    fl_cvar_t val;
    u32       hash;
    i32       next; /* -1 = end of chain */
};

struct fl_table {
    i32           arr_len;
    i32           arr_cap;
    fl_cvar_t    *arr;
    i32           hash_cnt;
    i32           hash_cap; /* power of 2 when > 0 */
    i32          *buckets;  /* hash_cap indices into entries, -1 = empty */
    struct fl_kv *entries;
    void         *spec_ptr;
};

struct fl_multi {
    i32        count;
    i32        cap;
    fl_cvar_t *items;
};

struct fl_closure {
    void       *fn; /* fl_cvar_t (*)(fl_cvar_t *args, i32 nargs, fl_cvar_t **upvals) */
    i32         upval_count;
    i32         arity;
    i32         is_vararg;
    i32         pad;
    fl_cvar_t **upvals;
};

struct fl_ctx {
    u64         arena_base;
    u64         arena_curr;
    u64         arena_end;
    i32         has_jmp;
    i32         err_code;
    u64         jmp_buf[8];
    const char *err_msg;
};

typedef struct fl_str     fl_str_t;
typedef struct fl_kv      fl_kv_t;
typedef struct fl_table   fl_table_t;
typedef struct fl_multi   fl_multi_t;
typedef struct fl_closure fl_closure_t;
typedef struct fl_ctx     fl_ctx_t;

static u8            boot_arena_mem[FL_BOOT_ARENA_BYTES];
static struct fl_ctx boot_ctx;
static i32           boot_ctx_ready;

static u8            irq_arena_mem[FL_IRQ_CPUS][FL_IRQ_ARENA_BYTES];
static struct fl_ctx irq_ctxs[FL_IRQ_CPUS];

/* Pluggable scheduler/host hooks. */
struct fl_ctx *(*fl_ctx_current_hook)(void);
void           (*fl_panic_hook)(const char *msg);
u64            (*fl_arena_grow_hook)(struct fl_ctx *ctx, u64 min_bytes);

/* 8-byte aligned empty singleton string (len=0, hash=2166136261U). */
static const struct {
    u64 hdr;
    u8  nul[8];
} empty_str_holder = { 9298483204964352000ULL, { 0, 0, 0, 0, 0, 0, 0, 0 } };

/* --------------------------------------------------------------------------
 * Low-level memory & MMIO primitives
 * ------------------------------------------------------------------------ */

u8  fl_r8(u64 addr)  { return *(u8 *)addr; }
u16 fl_r16(u64 addr) { return *(u16 *)addr; }
u32 fl_r32(u64 addr) { return *(u32 *)addr; }
u64 fl_r64(u64 addr) { return *(u64 *)addr; }

i64 fl_s8(u64 addr)  { return (i64)(*(i8 *)addr); }
i64 fl_s16(u64 addr) { return (i64)(*(i16 *)addr); }
i64 fl_s32(u64 addr) { return (i64)(*(i32 *)addr); }

void fl_w8(u64 addr, u64 val)  { *(u8 *)addr  = (u8)val; }
void fl_w16(u64 addr, u64 val) { *(u16 *)addr = (u16)val; }
void fl_w32(u64 addr, u64 val) { *(u32 *)addr = (u32)val; }
void fl_w64(u64 addr, u64 val) { *(u64 *)addr = val; }

u8  fl_vr8(u64 addr)  { return *(volatile u8 *)addr; }
u16 fl_vr16(u64 addr) { return *(volatile u16 *)addr; }
u32 fl_vr32(u64 addr) { return *(volatile u32 *)addr; }
u64 fl_vr64(u64 addr) { return *(volatile u64 *)addr; }

void fl_vw8(u64 addr, u64 val)  { *(volatile u8 *)addr  = (u8)val; }
void fl_vw16(u64 addr, u64 val) { *(volatile u16 *)addr = (u16)val; }
void fl_vw32(u64 addr, u64 val) { *(volatile u32 *)addr = (u32)val; }
void fl_vw64(u64 addr, u64 val) { *(volatile u64 *)addr = val; }

void fl_memset(u64 dst, i64 byte_val, u64 len) {
    u8 *d = (u8 *)dst;
    u8  b = (u8)byte_val;
    u64 i;
    for (i = 0; i < len; i++) {
        d[i] = b;
    }
}

void fl_memcpy(u64 dst, u64 src, u64 len) {
    u8       *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    u64       i;
    for (i = 0; i < len; i++) {
        d[i] = s[i];
    }
}

void fl_memmove(u64 dst, u64 src, u64 len) {
    u8       *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    u64       i;
    if (d == s || len == 0) {
        return;
    }
    if (d < s) {
        for (i = 0; i < len; i++) {
            d[i] = s[i];
        }
    } else {
        i = len;
        while (i > 0) {
            i--;
            d[i] = s[i];
        }
    }
}

i64 fl_memcmp(u64 a, u64 b, u64 len) {
    const u8 *pa = (const u8 *)a;
    const u8 *pb = (const u8 *)b;
    u64       i;
    for (i = 0; i < len; i++) {
        if (pa[i] != pb[i]) {
            return (i64)pa[i] - (i64)pb[i];
        }
    }
    return 0;
}

/* --------------------------------------------------------------------------
 * Execution Context & Watermark Frame Arena
 * ------------------------------------------------------------------------ */

void fl_ctx_init(struct fl_ctx *ctx, u64 base, u64 size) {
    u64 aligned = (base + 7ULL) & ~7ULL;
    u64 end     = base + size;
    ctx->arena_base = aligned;
    ctx->arena_curr = aligned;
    ctx->arena_end  = end & ~7ULL;
    ctx->has_jmp    = 0;
    ctx->err_code   = 0;
    ctx->err_msg    = 0;
}

static void ensure_boot_ctx(void) {
    u32 cpu;
    if (boot_ctx_ready) {
        return;
    }
    fl_ctx_init(&boot_ctx, (u64)&boot_arena_mem[0], FL_BOOT_ARENA_BYTES);
    for (cpu = 0; cpu < FL_IRQ_CPUS; cpu++) {
        fl_ctx_init(&irq_ctxs[cpu], (u64)&irq_arena_mem[cpu][0], FL_IRQ_ARENA_BYTES);
    }
    boot_ctx_ready = 1;
}

struct fl_ctx *fl_ctx_boot(void) {
    ensure_boot_ctx();
    return &boot_ctx;
}

struct fl_ctx *fl_ctx_irq(u32 cpu) {
    ensure_boot_ctx();
    if (cpu >= FL_IRQ_CPUS) {
        cpu = 0;
    }
    return &irq_ctxs[cpu];
}

struct fl_ctx *fl_ctx_get(void) {
    if (fl_ctx_current_hook) {
        struct fl_ctx *c = fl_ctx_current_hook();
        if (c) {
            return c;
        }
    }
    ensure_boot_ctx();
    return &boot_ctx;
}

void fl_freeze_init(void) {
    struct fl_ctx *ctx = fl_ctx_get();
    ctx->arena_base    = (ctx->arena_curr + 7ULL) & ~7ULL;
    ctx->arena_curr    = ctx->arena_base;
}

void fl_throw(const char *msg) {
    struct fl_ctx *ctx = fl_ctx_get();
    ctx->err_msg  = msg ? msg : "fakelua runtime error";
    ctx->err_code = -1;
    if (ctx->has_jmp) {
        fl_longjmp(&ctx->jmp_buf[0], 1);
    }
    if (fl_panic_hook) {
        fl_panic_hook(ctx->err_msg);
    }
    for (;;) {
    }
}

u64 fl_mark(void) {
    struct fl_ctx *ctx = fl_ctx_get();
    return ctx->arena_curr;
}

void fl_release(u64 mark) {
    struct fl_ctx *ctx = fl_ctx_get();
    if (mark >= ctx->arena_base && mark <= ctx->arena_end) {
        ctx->arena_curr = (mark + 7ULL) & ~7ULL;
    }
}

void fl_reset(void) {
    struct fl_ctx *ctx = fl_ctx_get();
    ctx->arena_curr = ctx->arena_base;
}

u64 fl_arena_used(void) {
    struct fl_ctx *ctx = fl_ctx_get();
    return ctx->arena_curr - ctx->arena_base;
}

void *fl_alloc(u64 size) {
    struct fl_ctx *ctx = fl_ctx_get();
    u64            aligned_sz;
    u64            p;
    if (size > 0x40000000ULL) {
        fl_throw("fakelua allocation size overflow");
        return 0;
    }
    aligned_sz = (size + 7ULL) & ~7ULL;
    if (aligned_sz == 0) {
        aligned_sz = 8;
    }
    if (ctx->arena_curr + aligned_sz > ctx->arena_end) {
        if (fl_arena_grow_hook) {
            u64 p2 = fl_arena_grow_hook(ctx, aligned_sz);
            if (p2 != 0) {
                fl_memset(p2, 0, aligned_sz);
                return (void *)p2;
            }
        }
        fl_throw("fakelua arena out of memory");
        return 0;
    }
    p               = ctx->arena_curr;
    ctx->arena_curr = p + aligned_sz;
    fl_memset(p, 0, aligned_sz);
    return (void *)p;
}

fl_cvar_t *fl_box_cell(fl_cvar_t init_val) {
    fl_cvar_t *cell = (fl_cvar_t *)fl_alloc(sizeof(fl_cvar_t));
    *cell = init_val;
    return cell;
}

/* --------------------------------------------------------------------------
 * Hashing & String Operations
 * ------------------------------------------------------------------------ */

u32 fl_hash_bytes(const u8 *p, i32 len) {
    u32 h = 2166136261U;
    i32 i;
    for (i = 0; i < len; i++) {
        h = (h ^ (u32)p[i]) * 16777619U;
    }
    return h;
}

static u64 make_str_hdr(i32 len, u32 hash) {
    return ((u64)(u32)len) | (((u64)hash) << 32);
}

static i32 str_hdr_len(const struct fl_str *s) {
    return s ? (i32)(u32)(s->hdr & 0xFFFFFFFFULL) : 0;
}

static u32 str_hdr_hash(const struct fl_str *s) {
    return s ? (u32)(s->hdr >> 32) : 2166136261U;
}

struct fl_str *fl_str_empty(void) {
    return (struct fl_str *)&empty_str_holder;
}

const char *fl_str_data(const struct fl_str *s) {
    if (!s) {
        return (const char *)&empty_str_holder.nul[0];
    }
    return (const char *)((u64)s + 8ULL);
}

i64 fl_str_len(const struct fl_str *s) {
    return (i64)str_hdr_len(s);
}

struct fl_str *fl_str_new(const char *src, i64 len) {
    struct fl_str *s;
    u8            *dst;
    u32            h;
    if (len <= 0 || !src) {
        return fl_str_empty();
    }
    s        = (struct fl_str *)fl_alloc(8ULL + (u64)len + 1ULL);
    h        = fl_hash_bytes((const u8 *)src, (i32)len);
    s->hdr   = make_str_hdr((i32)len, h);
    dst      = (u8 *)((u64)s + 8ULL);
    fl_memcpy((u64)dst, (u64)src, (u64)len);
    dst[len] = 0;
    return s;
}

struct fl_str *fl_str_cstr(const char *cstr) {
    i64 n = 0;
    if (!cstr) {
        return fl_str_empty();
    }
    while (cstr[n] != 0) {
        n++;
    }
    return fl_str_new(cstr, n);
}

i32 fl_str_eq(const struct fl_str *a, const struct fl_str *b) {
    if (a == b) {
        return 1;
    }
    if (!a || !b) {
        return (str_hdr_len(a) == 0 && str_hdr_len(b) == 0) ? 1 : 0;
    }
    if (a->hdr != b->hdr) {
        return 0;
    }
    return fl_memcmp((u64)fl_str_data(a), (u64)fl_str_data(b), (u64)str_hdr_len(a)) == 0 ? 1 : 0;
}

i64 fl_str_cmp(const struct fl_str *a, const struct fl_str *b) {
    i32       la = str_hdr_len(a);
    i32       lb = str_hdr_len(b);
    i32       mn = la < lb ? la : lb;
    const u8 *pa = (const u8 *)fl_str_data(a);
    const u8 *pb = (const u8 *)fl_str_data(b);
    i32       i;
    for (i = 0; i < mn; i++) {
        if (pa[i] != pb[i]) {
            return (i64)pa[i] - (i64)pb[i];
        }
    }
    return (i64)la - (i64)lb;
}

struct fl_str *fl_str_concat(const struct fl_str *a, const struct fl_str *b) {
    i32            la = str_hdr_len(a);
    i32            lb = str_hdr_len(b);
    struct fl_str *s;
    u8            *dst;
    if (la == 0) {
        return b ? (struct fl_str *)b : fl_str_empty();
    }
    if (lb == 0) {
        return (struct fl_str *)a;
    }
    s            = (struct fl_str *)fl_alloc(8ULL + (u64)(la + lb) + 1ULL);
    dst          = (u8 *)((u64)s + 8ULL);
    fl_memcpy((u64)dst, (u64)fl_str_data(a), (u64)la);
    fl_memcpy((u64)(dst + la), (u64)fl_str_data(b), (u64)lb);
    dst[la + lb] = 0;
    s->hdr       = make_str_hdr(la + lb, fl_hash_bytes(dst, la + lb));
    return s;
}

struct fl_str *fl_str_sub(const struct fl_str *s, i64 start_idx, i64 end_idx) {
    i64 len = (i64)str_hdr_len(s);
    if (len == 0) {
        return fl_str_empty();
    }
    if (start_idx < 0) {
        start_idx = len + start_idx + 1;
    }
    if (end_idx < 0) {
        end_idx = len + end_idx + 1;
    }
    if (start_idx < 1) {
        start_idx = 1;
    }
    if (end_idx > len) {
        end_idx = len;
    }
    if (start_idx > end_idx) {
        return fl_str_empty();
    }
    return fl_str_new(fl_str_data(s) + (start_idx - 1), end_idx - start_idx + 1);
}

i64 fl_str_byte(const struct fl_str *s, i64 idx) {
    i64 len = (i64)str_hdr_len(s);
    if (idx < 0) {
        idx = len + idx + 1;
    }
    if (idx < 1 || idx > len) {
        return -1;
    }
    return (i64)((const u8 *)fl_str_data(s))[idx - 1];
}

struct fl_str *fl_str_char1(i64 b) {
    char c = (char)(b & 0xFF);
    return fl_str_new(&c, 1);
}

struct fl_str *fl_str_rep(const struct fl_str *s, i64 n, const struct fl_str *sep) {
    i64            slen   = (i64)str_hdr_len(s);
    i64            seplen = (i64)str_hdr_len(sep);
    i64            total;
    struct fl_str *out;
    u8            *dst;
    i64            off = 0;
    i64            i;
    if (n <= 0 || (slen == 0 && (seplen == 0 || n == 1))) {
        return fl_str_empty();
    }
    total = slen * n + seplen * (n - 1);
    if (total <= 0) {
        return fl_str_empty();
    }
    out = (struct fl_str *)fl_alloc(8ULL + (u64)total + 1ULL);
    dst = (u8 *)((u64)out + 8ULL);
    for (i = 0; i < n; i++) {
        if (i > 0 && seplen > 0) {
            fl_memcpy((u64)(dst + off), (u64)fl_str_data(sep), (u64)seplen);
            off += seplen;
        }
        if (slen > 0) {
            fl_memcpy((u64)(dst + off), (u64)fl_str_data(s), (u64)slen);
            off += slen;
        }
    }
    dst[total] = 0;
    out->hdr   = make_str_hdr((i32)total, fl_hash_bytes(dst, (i32)total));
    return out;
}

i64 fl_str_find_plain(const struct fl_str *s, const struct fl_str *pat, i64 init_idx) {
    i64         slen = (i64)str_hdr_len(s);
    i64         plen = (i64)str_hdr_len(pat);
    const char *sd   = fl_str_data(s);
    const char *pd   = fl_str_data(pat);
    i64         pos;
    if (init_idx < 0) {
        init_idx = slen + init_idx + 1;
    }
    if (init_idx < 1) {
        init_idx = 1;
    }
    if (init_idx > slen + 1) {
        return 0;
    }
    if (plen == 0) {
        return init_idx;
    }
    for (pos = init_idx - 1; pos + plen <= slen; pos++) {
        if (sd[pos] == pd[0] && fl_memcmp((u64)(sd + pos), (u64)pd, (u64)plen) == 0) {
            return pos + 1;
        }
    }
    return 0;
}

struct fl_str *fl_int_to_str(i64 val) {
    char buf[32];
    u64  mag;
    i32  neg = 0;
    i32  pos = 31;
    buf[pos] = 0;
    if (val < 0) {
        neg = 1;
        mag = (u64)(-(val + 1)) + 1ULL;
    } else {
        mag = (u64)val;
    }
    if (mag == 0) {
        pos--;
        buf[pos] = '0';
    } else {
        while (mag > 0) {
            pos--;
            buf[pos] = (char)('0' + (mag % 10ULL));
            mag /= 10ULL;
        }
    }
    if (neg) {
        pos--;
        buf[pos] = '-';
    }
    return fl_str_new(&buf[pos], 31 - pos);
}

/* --------------------------------------------------------------------------
 * 64-bit Tag-Boxed CVar Operations
 * ------------------------------------------------------------------------ */

fl_cvar_t fl_nil(void) {
    return 0ULL;
}

i32 fl_is_nil(fl_cvar_t v) {
    return v == 0ULL ? 1 : 0;
}

i32 fl_is_multi(fl_cvar_t v) {
    return (v & 7ULL) == FL_TAG_MULTI ? 1 : 0;
}

i32 fl_is_int(fl_cvar_t v) {
    u64 t = v & 7ULL;
    return (t == FL_TAG_SINT || t == FL_TAG_BINT) ? 1 : 0;
}

const struct fl_multi *fl_as_multi(fl_cvar_t v) {
    if ((v & 7ULL) != FL_TAG_MULTI) {
        return 0;
    }
    return (const struct fl_multi *)(v & ~7ULL);
}

fl_cvar_t fl_box_bool(i64 b) {
    return b ? 11ULL : 3ULL;
}

fl_cvar_t fl_box_int(i64 x) {
    /* Check if x fits in signed 61-bit integer: (x << 3) >> 3 == x */
    u64 sh      = ((u64)x) << 3;
    i64 roundtr = ((i64)sh) >> 3;
    if (roundtr == x) {
        return sh | (u64)FL_TAG_SINT;
    }
    {
        i64 *cell = (i64 *)fl_alloc(8ULL);
        *cell     = x;
        return ((u64)cell) | (u64)FL_TAG_BINT;
    }
}

fl_cvar_t fl_box_str(struct fl_str *s) {
    const struct fl_str *p = s ? s : fl_str_empty();
    return ((u64)p) | (u64)FL_TAG_STR;
}

fl_cvar_t fl_box_rostr(const void *ro_str_hdr) {
    if (((u64)ro_str_hdr & 7ULL) != 0ULL) {
        const struct fl_str *u = (const struct fl_str *)ro_str_hdr;
        return fl_box_str(fl_str_new((const char *)((u64)u + 8ULL), (i64)str_hdr_len(u)));
    }
    return ((u64)ro_str_hdr) | (u64)FL_TAG_STR;
}

fl_cvar_t fl_box_table(struct fl_table *t) {
    return ((u64)t) | (u64)FL_TAG_TABLE;
}

fl_cvar_t fl_box_multi(struct fl_multi *m) {
    return ((u64)m) | (u64)FL_TAG_MULTI;
}

fl_cvar_t fl_box_closure(struct fl_closure *cl) {
    return ((u64)cl) | (u64)FL_TAG_CLOSURE;
}

fl_cvar_t fl_first(fl_cvar_t v) {
    if ((v & 7ULL) == FL_TAG_MULTI) {
        const struct fl_multi *m = (const struct fl_multi *)(v & ~7ULL);
        if (!m || m->count <= 0) {
            return 0ULL;
        }
        return m->items[0];
    }
    return v;
}

fl_cvar_t fl_nth(fl_cvar_t v, i32 idx) {
    if ((v & 7ULL) == FL_TAG_MULTI) {
        const struct fl_multi *m = (const struct fl_multi *)(v & ~7ULL);
        if (!m || idx < 0 || idx >= m->count) {
            return 0ULL;
        }
        return m->items[idx];
    }
    return idx == 0 ? v : 0ULL;
}

i64 fl_truthy(fl_cvar_t v) {
    v = fl_first(v);
    if (v == 0ULL || v == 3ULL) {
        return 0;
    }
    return 1;
}

i64 fl_unbox_int(fl_cvar_t v) {
    u64 t;
    v = fl_first(v);
    t = v & 7ULL;
    if (t == FL_TAG_SINT) {
        return ((i64)v) >> 3;
    }
    if (t == FL_TAG_BINT) {
        return *(const i64 *)(v & ~7ULL);
    }
    fl_throw("expected integer value");
    return 0;
}

struct fl_str *fl_unbox_str(fl_cvar_t v) {
    v = fl_first(v);
    if ((v & 7ULL) != FL_TAG_STR) {
        fl_throw("expected string value");
        return 0;
    }
    return (struct fl_str *)(v & ~7ULL);
}

struct fl_table *fl_unbox_table(fl_cvar_t v) {
    u64 p;
    v = fl_first(v);
    p = v & ~7ULL;
    if ((v & 7ULL) != FL_TAG_TABLE || p == 0) {
        fl_throw("expected table value");
        return 0;
    }
    return (struct fl_table *)p;
}

i32 fl_cvar_eq(fl_cvar_t a, fl_cvar_t b) {
    u64 ta;
    u64 tb;
    a  = fl_first(a);
    b  = fl_first(b);
    ta = a & 7ULL;
    tb = b & 7ULL;
    if ((ta == FL_TAG_SINT || ta == FL_TAG_BINT) && (tb == FL_TAG_SINT || tb == FL_TAG_BINT)) {
        return fl_unbox_int(a) == fl_unbox_int(b) ? 1 : 0;
    }
    if (ta != tb) {
        return 0;
    }
    if (a == b) {
        return 1;
    }
    if (ta == FL_TAG_STR) {
        return fl_str_eq((const struct fl_str *)(a & ~7ULL), (const struct fl_str *)(b & ~7ULL));
    }
    return 0;
}

static u32 cvar_key_hash(fl_cvar_t k) {
    u64 tk = k & 7ULL;
    if (tk == FL_TAG_SINT || tk == FL_TAG_BINT) {
        u64 x = (u64)fl_unbox_int(k);
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
        x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
        return (u32)(x ^ (x >> 31));
    }
    if (tk == FL_TAG_STR) {
        return str_hdr_hash((const struct fl_str *)(k & ~7ULL));
    }
    return (u32)((k >> 3) ^ (tk * 2654435761ULL));
}

/* --------------------------------------------------------------------------
 * Hybrid Lua Table (1-based dense array + open-chained hash part)
 * ------------------------------------------------------------------------ */

struct fl_table *fl_tbl_new(i32 arr_hint, i32 hash_hint) {
    struct fl_table *t = (struct fl_table *)fl_alloc(sizeof(struct fl_table));
    i32              cap;
    i32              i;
    if (arr_hint > 0) {
        cap = 8;
        while (cap < arr_hint) {
            cap *= 2;
        }
        t->arr     = (fl_cvar_t *)fl_alloc((u64)cap * sizeof(fl_cvar_t));
        t->arr_cap = cap;
    }
    if (hash_hint > 0) {
        cap = 8;
        while (cap < hash_hint * 2) {
            cap *= 2;
        }
        t->hash_cap = cap;
        t->buckets  = (i32 *)fl_alloc((u64)cap * sizeof(i32));
        t->entries  = (struct fl_kv *)fl_alloc((u64)cap * sizeof(struct fl_kv));
        for (i = 0; i < cap; i++) {
            t->buckets[i] = -1;
        }
    }
    return t;
}

static void tbl_grow_arr(struct fl_table *t, i32 min_idx) {
    i32        new_cap = t->arr_cap > 0 ? t->arr_cap : 8;
    fl_cvar_t *na;
    while (new_cap < min_idx) {
        new_cap *= 2;
    }
    na = (fl_cvar_t *)fl_alloc((u64)new_cap * sizeof(fl_cvar_t));
    if (t->arr_cap > 0) {
        fl_memcpy((u64)na, (u64)t->arr, (u64)t->arr_cap * sizeof(fl_cvar_t));
    }
    t->arr     = na;
    t->arr_cap = new_cap;
}

static void tbl_rehash(struct fl_table *t) {
    i32           new_cap = t->hash_cap > 0 ? t->hash_cap * 2 : 8;
    i32          *nb      = (i32 *)fl_alloc((u64)new_cap * sizeof(i32));
    struct fl_kv *ne      = (struct fl_kv *)fl_alloc((u64)new_cap * sizeof(struct fl_kv));
    i32           mask    = new_cap - 1;
    i32           cnt     = 0;
    i32           i;
    for (i = 0; i < new_cap; i++) {
        nb[i] = -1;
    }
    for (i = 0; i < t->hash_cnt; i++) {
        struct fl_kv *old = &t->entries[i];
        i32           b;
        if (old->val == 0ULL) {
            continue;
        }
        b            = (i32)(old->hash & (u32)mask);
        ne[cnt].key  = old->key;
        ne[cnt].val  = old->val;
        ne[cnt].hash = old->hash;
        ne[cnt].next = nb[b];
        nb[b]        = cnt;
        cnt++;
    }
    t->buckets  = nb;
    t->entries  = ne;
    t->hash_cap = new_cap;
    t->hash_cnt = cnt;
}

fl_cvar_t fl_tbl_get_int(struct fl_table *t, i64 k) {
    fl_cvar_t key;
    u32       h;
    i32       idx;
    if (!t) {
        fl_throw("attempt to index a nil table");
    }
    if (k >= 1 && k <= (i64)t->arr_cap) {
        return t->arr[k - 1];
    }
    if (t->hash_cap == 0) {
        return 0ULL;
    }
    key = fl_box_int(k);
    h   = cvar_key_hash(key);
    idx = t->buckets[h & (u32)(t->hash_cap - 1)];
    while (idx >= 0) {
        struct fl_kv *e = &t->entries[idx];
        if (fl_is_int(e->key) && fl_unbox_int(e->key) == k) {
            return e->val;
        }
        idx = e->next;
    }
    return 0ULL;
}

void fl_tbl_set_int(struct fl_table *t, i64 k, fl_cvar_t val) {
    fl_cvar_t key;
    u32       h;
    i32       b;
    i32       idx;
    val = fl_first(val);
    if (!t) {
        fl_throw("attempt to index a nil table");
    }
    if (k >= 1 && (k <= (i64)t->arr_cap || k <= (i64)(t->arr_len + 1) * 2)) {
        if (k > (i64)t->arr_cap) {
            tbl_grow_arr(t, (i32)k);
        }
        t->arr[k - 1] = val;
        if (val != 0ULL) {
            if (k == (i64)t->arr_len + 1) {
                t->arr_len = (i32)k;
                while (t->arr_len < t->arr_cap && t->arr[t->arr_len] != 0ULL) {
                    t->arr_len++;
                }
            }
        } else if (k <= (i64)t->arr_len) {
            t->arr_len = (i32)(k - 1);
        }
        return;
    }
    if (t->hash_cnt * 4 >= t->hash_cap * 3) {
        tbl_rehash(t);
    }
    key = fl_box_int(k);
    h   = cvar_key_hash(key);
    b   = (i32)(h & (u32)(t->hash_cap - 1));
    idx = t->buckets[b];
    while (idx >= 0) {
        struct fl_kv *e = &t->entries[idx];
        if (fl_is_int(e->key) && fl_unbox_int(e->key) == k) {
            e->val = val;
            return;
        }
        idx = e->next;
    }
    if (val == 0ULL) {
        return;
    }
    idx                  = t->hash_cnt++;
    t->entries[idx].key  = key;
    t->entries[idx].val  = val;
    t->entries[idx].hash = h;
    t->entries[idx].next = t->buckets[b];
    t->buckets[b]        = idx;
}

fl_cvar_t fl_tbl_get_str(struct fl_table *t, const struct fl_str *k) {
    u32 h;
    i32 idx;
    if (!t) {
        fl_throw("attempt to index a nil table");
    }
    if (t->hash_cap == 0 || !k) {
        return 0ULL;
    }
    h   = str_hdr_hash(k);
    idx = t->buckets[h & (u32)(t->hash_cap - 1)];
    while (idx >= 0) {
        struct fl_kv *e = &t->entries[idx];
        if ((e->key & 7ULL) == FL_TAG_STR && fl_str_eq((const struct fl_str *)(e->key & ~7ULL), k)) {
            return e->val;
        }
        idx = e->next;
    }
    return 0ULL;
}

void fl_tbl_set_str(struct fl_table *t, struct fl_str *k, fl_cvar_t val) {
    u32 h;
    i32 b;
    i32 idx;
    val = fl_first(val);
    if (!t || !k) {
        fl_throw("attempt to index table with nil key");
    }
    if (t->hash_cnt * 4 >= t->hash_cap * 3) {
        tbl_rehash(t);
    }
    h   = str_hdr_hash(k);
    b   = (i32)(h & (u32)(t->hash_cap - 1));
    idx = t->buckets[b];
    while (idx >= 0) {
        struct fl_kv *e = &t->entries[idx];
        if ((e->key & 7ULL) == FL_TAG_STR && fl_str_eq((const struct fl_str *)(e->key & ~7ULL), k)) {
            e->val = val;
            return;
        }
        idx = e->next;
    }
    if (val == 0ULL) {
        return;
    }
    idx                  = t->hash_cnt++;
    t->entries[idx].key  = fl_box_str(k);
    t->entries[idx].val  = val;
    t->entries[idx].hash = h;
    t->entries[idx].next = t->buckets[b];
    t->buckets[b]        = idx;
}

fl_cvar_t fl_tbl_get(struct fl_table *t, fl_cvar_t key) {
    u32 h;
    i32 idx;
    key = fl_first(key);
    if (!t) {
        fl_throw("attempt to index a nil table");
    }
    if (fl_is_int(key)) {
        return fl_tbl_get_int(t, fl_unbox_int(key));
    }
    if ((key & 7ULL) == FL_TAG_STR) {
        return fl_tbl_get_str(t, (const struct fl_str *)(key & ~7ULL));
    }
    if (key == 0ULL || t->hash_cap == 0) {
        return 0ULL;
    }
    h   = cvar_key_hash(key);
    idx = t->buckets[h & (u32)(t->hash_cap - 1)];
    while (idx >= 0) {
        struct fl_kv *e = &t->entries[idx];
        if (fl_cvar_eq(e->key, key)) {
            return e->val;
        }
        idx = e->next;
    }
    return 0ULL;
}

void fl_tbl_set(struct fl_table *t, fl_cvar_t key, fl_cvar_t val) {
    u32 h;
    i32 b;
    i32 idx;
    key = fl_first(key);
    val = fl_first(val);
    if (!t) {
        fl_throw("attempt to index a nil table");
    }
    if (key == 0ULL) {
        fl_throw("table index is nil");
    }
    if (fl_is_int(key)) {
        fl_tbl_set_int(t, fl_unbox_int(key), val);
        return;
    }
    if ((key & 7ULL) == FL_TAG_STR) {
        fl_tbl_set_str(t, (struct fl_str *)(key & ~7ULL), val);
        return;
    }
    if (t->hash_cnt * 4 >= t->hash_cap * 3) {
        tbl_rehash(t);
    }
    h   = cvar_key_hash(key);
    b   = (i32)(h & (u32)(t->hash_cap - 1));
    idx = t->buckets[b];
    while (idx >= 0) {
        struct fl_kv *e = &t->entries[idx];
        if (fl_cvar_eq(e->key, key)) {
            e->val = val;
            return;
        }
        idx = e->next;
    }
    if (val == 0ULL) {
        return;
    }
    idx                  = t->hash_cnt++;
    t->entries[idx].key  = key;
    t->entries[idx].val  = val;
    t->entries[idx].hash = h;
    t->entries[idx].next = t->buckets[b];
    t->buckets[b]        = idx;
}

i64 fl_tbl_len(struct fl_table *t) {
    i64 n;
    if (!t) {
        fl_throw("attempt to get length of a nil table");
    }
    n = (i64)t->arr_len;
    while (fl_tbl_get_int(t, n + 1) != 0ULL) {
        n++;
    }
    return n;
}

void fl_tbl_insert2(struct fl_table *t, fl_cvar_t val) {
    i64 n = fl_tbl_len(t);
    fl_tbl_set_int(t, n + 1, val);
}

void fl_tbl_insert3(struct fl_table *t, i64 pos, fl_cvar_t val) {
    i64 n = fl_tbl_len(t);
    i64 i;
    if (pos < 1 || pos > n + 1) {
        fl_throw("bad argument #2 to 'table.insert' (position out of bounds)");
    }
    for (i = n; i >= pos; i--) {
        fl_tbl_set_int(t, i + 1, fl_tbl_get_int(t, i));
    }
    fl_tbl_set_int(t, pos, val);
}

fl_cvar_t fl_tbl_remove(struct fl_table *t, i64 pos, i32 has_pos) {
    i64       n = fl_tbl_len(t);
    fl_cvar_t old;
    i64       i;
    if (!has_pos) {
        pos = n;
    }
    if (n == 0 && (pos == 0 || pos == 1)) {
        return 0ULL;
    }
    if (pos < 1 || pos > n) {
        fl_throw("bad argument #2 to 'table.remove' (position out of bounds)");
    }
    old = fl_tbl_get_int(t, pos);
    for (i = pos; i < n; i++) {
        fl_tbl_set_int(t, i, fl_tbl_get_int(t, i + 1));
    }
    fl_tbl_set_int(t, n, 0ULL);
    return old;
}

struct fl_str *fl_tbl_concat(struct fl_table *t, const struct fl_str *sep, i64 start_i, i64 end_j) {
    i64            seplen = (i64)str_hdr_len(sep);
    i64            total  = 0;
    i64            cnt;
    i64            k;
    struct fl_str *out;
    u8            *dst;
    i64            off = 0;
    if (!t) {
        fl_throw("bad argument #1 to 'table.concat' (table expected)");
    }
    if (start_i > end_j) {
        return fl_str_empty();
    }
    cnt = end_j - start_i + 1;
    for (k = start_i; k <= end_j; k++) {
        fl_cvar_t v = fl_tbl_get_int(t, k);
        if ((v & 7ULL) == FL_TAG_STR) {
            total += fl_str_len((const struct fl_str *)(v & ~7ULL));
        } else if (fl_is_int(v)) {
            struct fl_str *is = fl_int_to_str(fl_unbox_int(v));
            fl_tbl_set_int(t, k, fl_box_str(is));
            total += fl_str_len(is);
        } else {
            fl_throw("invalid value in table for 'table.concat'");
        }
    }
    total += seplen * (cnt - 1);
    if (total <= 0) {
        return fl_str_empty();
    }
    out = (struct fl_str *)fl_alloc(8ULL + (u64)total + 1ULL);
    dst = (u8 *)((u64)out + 8ULL);
    for (k = start_i; k <= end_j; k++) {
        fl_cvar_t           v  = fl_tbl_get_int(t, k);
        const struct fl_str *s  = (const struct fl_str *)(v & ~7ULL);
        i64                 sl = fl_str_len(s);
        if (k > start_i && seplen > 0) {
            fl_memcpy((u64)(dst + off), (u64)fl_str_data(sep), (u64)seplen);
            off += seplen;
        }
        if (sl > 0) {
            fl_memcpy((u64)(dst + off), (u64)fl_str_data(s), (u64)sl);
            off += sl;
        }
    }
    dst[total] = 0;
    out->hdr   = make_str_hdr((i32)total, fl_hash_bytes(dst, (i32)total));
    return out;
}

fl_cvar_t fl_tbl_next(struct fl_table *t, fl_cvar_t prev_key, fl_cvar_t *out_val) {
    i32 start_arr  = 0;
    i32 start_hash = 0;
    i32 i;
    if (!t) {
        *out_val = 0ULL;
        return 0ULL;
    }
    if (prev_key != 0ULL) {
        if (fl_is_int(prev_key)) {
            i64 pk = fl_unbox_int(prev_key);
            if (pk >= 1 && pk <= (i64)t->arr_cap) {
                start_arr = (i32)pk;
            } else {
                start_arr = t->arr_cap;
                for (i = 0; i < t->hash_cnt; i++) {
                    if (fl_cvar_eq(t->entries[i].key, prev_key)) {
                        start_hash = i + 1;
                        break;
                    }
                }
                if (i == t->hash_cnt) {
                    *out_val = 0ULL;
                    return 0ULL;
                }
            }
        } else {
            start_arr = t->arr_cap;
            for (i = 0; i < t->hash_cnt; i++) {
                if (fl_cvar_eq(t->entries[i].key, prev_key)) {
                    start_hash = i + 1;
                    break;
                }
            }
            if (i == t->hash_cnt) {
                *out_val = 0ULL;
                return 0ULL;
            }
        }
    }
    for (i = start_arr; i < t->arr_cap; i++) {
        if (t->arr[i] != 0ULL) {
            *out_val = t->arr[i];
            return fl_box_int((i64)(i + 1));
        }
    }
    for (i = start_hash; i < t->hash_cnt; i++) {
        if (t->entries[i].val != 0ULL) {
            *out_val = t->entries[i].val;
            return t->entries[i].key;
        }
    }
    *out_val = 0ULL;
    return 0ULL;
}

/* --------------------------------------------------------------------------
 * Multi-Return, Closure Dispatch & Protected Calls (pcall)
 * ------------------------------------------------------------------------ */

struct fl_multi *fl_multi_new(i32 count) {
    struct fl_multi *m = (struct fl_multi *)fl_alloc(sizeof(struct fl_multi));
    if (count > 0) {
        m->items = (fl_cvar_t *)fl_alloc((u64)count * sizeof(fl_cvar_t));
        m->count = count;
        m->cap   = count;
    }
    return m;
}

fl_cvar_t fl_multi_get(const struct fl_multi *m, i32 idx) {
    if (!m || idx < 0 || idx >= m->count) {
        return 0ULL;
    }
    return m->items[idx];
}

struct fl_closure *fl_closure_new(void *fn, i32 upval_count, i32 arity, i32 is_vararg) {
    struct fl_closure *cl = (struct fl_closure *)fl_alloc(sizeof(struct fl_closure));
    cl->fn          = fn;
    cl->upval_count = upval_count;
    cl->arity       = arity;
    cl->is_vararg   = is_vararg;
    if (upval_count > 0) {
        cl->upvals = (fl_cvar_t **)fl_alloc((u64)upval_count * sizeof(fl_cvar_t *));
    }
    return cl;
}

fl_cvar_t fl_call_closure(fl_cvar_t fn_val, fl_cvar_t *args, i32 nargs) {
    struct fl_closure *cl;
    fl_cvar_t (*fp)(fl_cvar_t *, i32, fl_cvar_t **);
    u64 p;
    fn_val = fl_first(fn_val);
    p      = fn_val & ~7ULL;
    if ((fn_val & 7ULL) != FL_TAG_CLOSURE || p == 0) {
        fl_throw("attempt to call a non-function value");
    }
    cl = (struct fl_closure *)p;
    if (!cl->is_vararg && nargs != cl->arity) {
        fl_throw("function argument count mismatch (strict arity)");
    }
    if (cl->is_vararg && nargs < cl->arity) {
        fl_throw("insufficient arguments to vararg function");
    }
    fp = (fl_cvar_t (*)(fl_cvar_t *, i32, fl_cvar_t **))cl->fn;
    return fp(args, nargs, cl->upvals);
}

fl_cvar_t fl_pcall(fl_cvar_t fn_val, fl_cvar_t *args, i32 nargs) {
    struct fl_ctx   *ctx           = fl_ctx_get();
    i32              saved_has_jmp = ctx->has_jmp;
    u64              saved_jb[8];
    u64              saved_mark    = ctx->arena_curr;
    fl_cvar_t        res;
    struct fl_multi *out;
    i32              i;

    for (i = 0; i < 8; i++) {
        saved_jb[i] = ctx->jmp_buf[i];
    }
    ctx->has_jmp = 1;
    if (fl_setjmp(&ctx->jmp_buf[0]) == 0) {
        res          = fl_call_closure(fn_val, args, nargs);
        ctx->has_jmp = saved_has_jmp;
        for (i = 0; i < 8; i++) {
            ctx->jmp_buf[i] = saved_jb[i];
        }
        if ((res & 7ULL) == FL_TAG_MULTI) {
            const struct fl_multi *rm = (const struct fl_multi *)(res & ~7ULL);
            i32                    rc = rm ? rm->count : 0;
            out           = fl_multi_new(rc + 1);
            out->items[0] = fl_box_bool(1);
            for (i = 0; i < rc; i++) {
                out->items[i + 1] = rm->items[i];
            }
        } else {
            out           = fl_multi_new(2);
            out->items[0] = fl_box_bool(1);
            out->items[1] = res;
        }
        return fl_box_multi(out);
    }

    ctx->has_jmp = saved_has_jmp;
    for (i = 0; i < 8; i++) {
        ctx->jmp_buf[i] = saved_jb[i];
    }
    fl_release(saved_mark);
    out           = fl_multi_new(2);
    out->items[0] = fl_box_bool(0);
    out->items[1] = fl_box_str(fl_str_cstr(ctx->err_msg ? ctx->err_msg : "error"));
    return fl_box_multi(out);
}

/* --------------------------------------------------------------------------
 * Lua 5.4 Integer Math & Dynamic CVar Operators
 * ------------------------------------------------------------------------ */

i64 fl_idiv(i64 a, i64 b) {
    i64 q;
    i64 r;
    if (b == 0) {
        fl_throw("attempt to divide by zero");
    }
    if (a == (-9223372036854775807LL - 1LL) && b == -1LL) {
        return a;
    }
    q = a / b;
    r = a % b;
    if (r != 0 && ((r ^ b) < 0)) {
        q--;
    }
    return q;
}

i64 fl_imod(i64 a, i64 b) {
    i64 r;
    if (b == 0) {
        fl_throw("attempt to perform 'n%0'");
    }
    if (a == (-9223372036854775807LL - 1LL) && b == -1LL) {
        return 0;
    }
    r = a % b;
    if (r != 0 && ((r ^ b) < 0)) {
        r += b;
    }
    return r;
}

i64 fl_shl(i64 a, i64 b) {
    if (b >= 64 || b <= -64) {
        return 0;
    }
    if (b >= 0) {
        return (i64)((u64)a << (u64)b);
    }
    return (i64)((u64)a >> (u64)(-b));
}

i64 fl_shr(i64 a, i64 b) {
    if (b >= 64 || b <= -64) {
        return 0;
    }
    if (b >= 0) {
        return (i64)((u64)a >> (u64)b);
    }
    return (i64)((u64)a << (u64)(-b));
}

fl_cvar_t fl_dyn_add(fl_cvar_t a, fl_cvar_t b) {
    return fl_box_int((i64)((u64)fl_unbox_int(a) + (u64)fl_unbox_int(b)));
}

fl_cvar_t fl_dyn_sub(fl_cvar_t a, fl_cvar_t b) {
    return fl_box_int((i64)((u64)fl_unbox_int(a) - (u64)fl_unbox_int(b)));
}

fl_cvar_t fl_dyn_mul(fl_cvar_t a, fl_cvar_t b) {
    return fl_box_int((i64)((u64)fl_unbox_int(a) * (u64)fl_unbox_int(b)));
}

fl_cvar_t fl_dyn_idiv(fl_cvar_t a, fl_cvar_t b) {
    return fl_box_int(fl_idiv(fl_unbox_int(a), fl_unbox_int(b)));
}

fl_cvar_t fl_dyn_mod(fl_cvar_t a, fl_cvar_t b) {
    return fl_box_int(fl_imod(fl_unbox_int(a), fl_unbox_int(b)));
}

fl_cvar_t fl_dyn_band(fl_cvar_t a, fl_cvar_t b) {
    return fl_box_int(fl_unbox_int(a) & fl_unbox_int(b));
}

fl_cvar_t fl_dyn_bor(fl_cvar_t a, fl_cvar_t b) {
    return fl_box_int(fl_unbox_int(a) | fl_unbox_int(b));
}

fl_cvar_t fl_dyn_bxor(fl_cvar_t a, fl_cvar_t b) {
    return fl_box_int(fl_unbox_int(a) ^ fl_unbox_int(b));
}

fl_cvar_t fl_dyn_shl(fl_cvar_t a, fl_cvar_t b) {
    return fl_box_int(fl_shl(fl_unbox_int(a), fl_unbox_int(b)));
}

fl_cvar_t fl_dyn_shr(fl_cvar_t a, fl_cvar_t b) {
    return fl_box_int(fl_shr(fl_unbox_int(a), fl_unbox_int(b)));
}

fl_cvar_t fl_dyn_unm(fl_cvar_t a) {
    return fl_box_int((i64)(0ULL - (u64)fl_unbox_int(a)));
}

fl_cvar_t fl_dyn_bnot(fl_cvar_t a) {
    return fl_box_int(~fl_unbox_int(a));
}

fl_cvar_t fl_dyn_len(fl_cvar_t a) {
    u64 t;
    a = fl_first(a);
    t = a & 7ULL;
    if (t == FL_TAG_STR) {
        return fl_box_int(fl_str_len((const struct fl_str *)(a & ~7ULL)));
    }
    if (t == FL_TAG_TABLE) {
        return fl_box_int(fl_tbl_len((struct fl_table *)(a & ~7ULL)));
    }
    fl_throw("attempt to get length of non-string/non-table value");
    return 0ULL;
}

static const struct fl_str *to_concat_str(fl_cvar_t v) {
    u64 t;
    v = fl_first(v);
    t = v & 7ULL;
    if (t == FL_TAG_STR) {
        return (const struct fl_str *)(v & ~7ULL);
    }
    if (t == FL_TAG_SINT || t == FL_TAG_BINT) {
        return fl_int_to_str(fl_unbox_int(v));
    }
    fl_throw("attempt to concatenate non-string/non-integer value");
    return fl_str_empty();
}

fl_cvar_t fl_dyn_concat(fl_cvar_t a, fl_cvar_t b) {
    return fl_box_str(fl_str_concat(to_concat_str(a), to_concat_str(b)));
}

i32 fl_dyn_lt(fl_cvar_t a, fl_cvar_t b) {
    a = fl_first(a);
    b = fl_first(b);
    if (fl_is_int(a) && fl_is_int(b)) {
        return fl_unbox_int(a) < fl_unbox_int(b) ? 1 : 0;
    }
    if ((a & 7ULL) == FL_TAG_STR && (b & 7ULL) == FL_TAG_STR) {
        return fl_str_cmp((const struct fl_str *)(a & ~7ULL), (const struct fl_str *)(b & ~7ULL)) < 0 ? 1 : 0;
    }
    fl_throw("attempt to compare incompatible values");
    return 0;
}

i32 fl_dyn_le(fl_cvar_t a, fl_cvar_t b) {
    a = fl_first(a);
    b = fl_first(b);
    if (fl_is_int(a) && fl_is_int(b)) {
        return fl_unbox_int(a) <= fl_unbox_int(b) ? 1 : 0;
    }
    if ((a & 7ULL) == FL_TAG_STR && (b & 7ULL) == FL_TAG_STR) {
        return fl_str_cmp((const struct fl_str *)(a & ~7ULL), (const struct fl_str *)(b & ~7ULL)) <= 0 ? 1 : 0;
    }
    fl_throw("attempt to compare incompatible values");
    return 0;
}

/* --------------------------------------------------------------------------
 * Core Lua Built-in Functions
 * ------------------------------------------------------------------------ */

struct fl_str *fl_cvar_to_str(fl_cvar_t v) {
    u64 t;
    v = fl_first(v);
    if (v == 0ULL) {
        return fl_str_cstr("nil");
    }
    t = v & 7ULL;
    if (t == FL_TAG_STR) {
        return (struct fl_str *)(v & ~7ULL);
    }
    if (t == FL_TAG_SINT || t == FL_TAG_BINT) {
        return fl_int_to_str(fl_unbox_int(v));
    }
    if (t == FL_TAG_BOOL) {
        return fl_str_cstr(v == 11ULL ? "true" : "false");
    }
    if (t == FL_TAG_TABLE) {
        return fl_str_cstr("table");
    }
    if (t == FL_TAG_CLOSURE) {
        return fl_str_cstr("function");
    }
    return fl_str_cstr("value");
}

fl_cvar_t fl_std_tostring(fl_cvar_t v) {
    return fl_box_str(fl_cvar_to_str(v));
}

fl_cvar_t fl_std_type(fl_cvar_t v) {
    u64 t;
    v = fl_first(v);
    if (v == 0ULL) return fl_box_str(fl_str_cstr("nil"));
    t = v & 7ULL;
    if (t == FL_TAG_BOOL)    return fl_box_str(fl_str_cstr("boolean"));
    if (t == FL_TAG_SINT || t == FL_TAG_BINT) return fl_box_str(fl_str_cstr("number"));
    if (t == FL_TAG_STR)     return fl_box_str(fl_str_cstr("string"));
    if (t == FL_TAG_TABLE)   return fl_box_str(fl_str_cstr("table"));
    if (t == FL_TAG_CLOSURE) return fl_box_str(fl_str_cstr("function"));
    return fl_box_str(fl_str_cstr("unknown"));
}

fl_cvar_t fl_std_tonumber(fl_cvar_t v, i64 base) {
    const struct fl_str *s;
    const u8            *p;
    i32                  len;
    i32                  i      = 0;
    i32                  neg    = 0;
    u64                  acc    = 0;
    i32                  digits = 0;

    v = fl_first(v);
    if (fl_is_int(v) && (base == 0 || base == 10)) {
        return v;
    }
    if ((v & 7ULL) != FL_TAG_STR) {
        return 0ULL;
    }
    s   = (const struct fl_str *)(v & ~7ULL);
    p   = (const u8 *)fl_str_data(s);
    len = str_hdr_len(s);

    while (i < len && (p[i] == ' ' || p[i] == '\t' || p[i] == '\n' || p[i] == '\r')) {
        i++;
    }
    if (i < len && (p[i] == '-' || p[i] == '+')) {
        if (p[i] == '-') neg = 1;
        i++;
    }
    if (base == 0 || base == 10) {
        if (i + 1 < len && p[i] == '0' && (p[i + 1] == 'x' || p[i + 1] == 'X')) {
            base = 16;
            i += 2;
        } else if (base == 0) {
            base = 10;
        }
    }
    if (base < 2 || base > 36) {
        return 0ULL;
    }
    while (i < len) {
        u8  c = p[i];
        i32 d = -1;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            break;
        }
        if (c >= '0' && c <= '9') d = (i32)(c - '0');
        else if (c >= 'a' && c <= 'z') d = (i32)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'Z') d = (i32)(c - 'A' + 10);
        if (d < 0 || d >= (i32)base) {
            return 0ULL;
        }
        acc = acc * (u64)base + (u64)d;
        digits++;
        i++;
    }
    while (i < len && (p[i] == ' ' || p[i] == '\t' || p[i] == '\n' || p[i] == '\r')) {
        i++;
    }
    if (digits == 0 || i != len) {
        return 0ULL;
    }
    return fl_box_int(neg ? (i64)(0ULL - acc) : (i64)acc);
}

void fl_std_error(fl_cvar_t msg) {
    struct fl_str *s = fl_cvar_to_str(msg);
    fl_throw(fl_str_data(s));
}

fl_cvar_t fl_std_assert(fl_cvar_t cond, fl_cvar_t msg, i32 has_msg) {
    if (!fl_truthy(cond)) {
        if (has_msg) {
            fl_std_error(msg);
        } else {
            fl_throw("assertion failed!");
        }
    }
    return cond;
}

/* --------------------------------------------------------------------------
 * Dynamic String / Table Builtin Wrappers & Colon Method Dispatcher
 * ------------------------------------------------------------------------ */

fl_cvar_t fl_std_str_len(fl_cvar_t s_v) {
    struct fl_str *s = fl_unbox_str(s_v);
    return fl_box_int(fl_str_len(s));
}

fl_cvar_t fl_std_str_sub(fl_cvar_t s_v, fl_cvar_t i_v, fl_cvar_t j_v, i32 has_j) {
    struct fl_str *s = fl_unbox_str(s_v);
    i64            i = fl_unbox_int(i_v);
    i64            j = has_j ? fl_unbox_int(j_v) : -1;
    return fl_box_str(fl_str_sub(s, i, j));
}

fl_cvar_t fl_std_str_byte(fl_cvar_t s_v, fl_cvar_t i_v, i32 has_i) {
    struct fl_str *s = fl_unbox_str(s_v);
    i64            i = has_i ? fl_unbox_int(i_v) : 1;
    i64            b = fl_str_byte(s, i);
    if (b < 0) {
        return 0ULL;
    }
    return fl_box_int(b);
}

fl_cvar_t fl_std_str_char(fl_cvar_t *args, i32 nargs) {
    struct fl_str *s;
    u8            *dst;
    i32            i;
    if (nargs <= 0) {
        return fl_box_str(fl_str_empty());
    }
    s   = (struct fl_str *)fl_alloc(8ULL + (u64)nargs + 1ULL);
    dst = (u8 *)((u64)s + 8ULL);
    for (i = 0; i < nargs; i++) {
        i64 b = fl_unbox_int(args[i]);
        if (b < 0 || b > 255) {
            fl_throw("bad argument to 'string.char' (value out of range)");
        }
        dst[i] = (u8)b;
    }
    dst[nargs] = 0;
    s->hdr     = make_str_hdr(nargs, fl_hash_bytes(dst, nargs));
    return fl_box_str(s);
}

fl_cvar_t fl_std_str_find(fl_cvar_t s_v, fl_cvar_t pat_v, fl_cvar_t init_v, i32 has_init) {
    struct fl_str   *s    = fl_unbox_str(s_v);
    struct fl_str   *pat  = fl_unbox_str(pat_v);
    i64              init = (has_init && init_v != 0ULL) ? fl_unbox_int(init_v) : 1;
    i64              pos  = fl_str_find_plain(s, pat, init);
    struct fl_multi *m;
    if (pos == 0) {
        return 0ULL;
    }
    m           = fl_multi_new(2);
    m->items[0] = fl_box_int(pos);
    m->items[1] = fl_box_int(pos + fl_str_len(pat) - 1);
    return fl_box_multi(m);
}

fl_cvar_t fl_std_str_rep(fl_cvar_t s_v, fl_cvar_t n_v, fl_cvar_t sep_v, i32 has_sep) {
    struct fl_str *s   = fl_unbox_str(s_v);
    i64            n   = fl_unbox_int(n_v);
    struct fl_str *sep = (has_sep && sep_v != 0ULL) ? fl_unbox_str(sep_v) : fl_str_empty();
    return fl_box_str(fl_str_rep(s, n, sep));
}

fl_cvar_t fl_std_tbl_concat(fl_cvar_t t_v, fl_cvar_t sep_v, fl_cvar_t i_v, fl_cvar_t j_v, i32 nargs) {
    struct fl_table *t   = fl_unbox_table(t_v);
    struct fl_str   *sep = (nargs >= 2 && sep_v != 0ULL) ? fl_unbox_str(sep_v) : fl_str_empty();
    i64              si  = (nargs >= 3 && i_v != 0ULL) ? fl_unbox_int(i_v) : 1;
    i64              ej  = (nargs >= 4 && j_v != 0ULL) ? fl_unbox_int(j_v) : fl_tbl_len(t);
    return fl_box_str(fl_tbl_concat(t, sep, si, ej));
}

fl_cvar_t fl_call_method(fl_cvar_t recv, const struct fl_str *mname, fl_cvar_t *args, i32 nargs) {
    u64 rt;
    recv = fl_first(recv);
    rt   = recv & 7ULL;
    if (rt == FL_TAG_STR) {
        const char *mn = fl_str_data(mname);
        i64         ml = fl_str_len(mname);
        if (ml == 3 && mn[0] == 's' && mn[1] == 'u' && mn[2] == 'b') {
            if (nargs < 1 || nargs > 2) fl_throw("string:sub expects 1..2 arguments");
            return fl_std_str_sub(recv, args[0], nargs >= 2 ? args[1] : 0ULL, nargs >= 2 ? 1 : 0);
        }
        if (ml == 4 && mn[0] == 'b' && mn[1] == 'y' && mn[2] == 't' && mn[3] == 'e') {
            if (nargs > 1) fl_throw("string:byte expects 0..1 arguments");
            return fl_std_str_byte(recv, nargs >= 1 ? args[0] : 0ULL, nargs >= 1 ? 1 : 0);
        }
        if (ml == 3 && mn[0] == 'l' && mn[1] == 'e' && mn[2] == 'n') {
            if (nargs != 0) fl_throw("string:len expects 0 arguments");
            return fl_std_str_len(recv);
        }
        if (ml == 4 && mn[0] == 'f' && mn[1] == 'i' && mn[2] == 'n' && mn[3] == 'd') {
            if (nargs < 1 || nargs > 3) fl_throw("string:find expects 1..3 arguments");
            return fl_std_str_find(recv, args[0], nargs >= 2 ? args[1] : 0ULL, nargs >= 2 ? 1 : 0);
        }
        if (ml == 3 && mn[0] == 'r' && mn[1] == 'e' && mn[2] == 'p') {
            if (nargs < 1 || nargs > 2) fl_throw("string:rep expects 1..2 arguments");
            return fl_std_str_rep(recv, args[0], nargs >= 2 ? args[1] : 0ULL, nargs >= 2 ? 1 : 0);
        }
        fl_throw("unknown string method");
    }
    if (rt == FL_TAG_TABLE) {
        struct fl_table *t      = (struct fl_table *)(recv & ~7ULL);
        fl_cvar_t        fn_val = fl_tbl_get_str(t, mname);
        fl_cvar_t       *margs  = (fl_cvar_t *)fl_alloc((u64)(nargs + 1) * sizeof(fl_cvar_t));
        i32              i;
        margs[0] = recv;
        for (i = 0; i < nargs; i++) {
            margs[i + 1] = args[i];
        }
        return fl_call_closure(fn_val, margs, nargs + 1);
    }
    fl_throw("attempt to call method on non-table/non-string value");
    return 0ULL;
}
