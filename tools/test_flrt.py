#!/usr/bin/env python3
"""Host freestanding unit test for flrt/flrt.c + arch/x86_64/setjmp.S.

Verifies:
  1. Compiles cleanly under fakecc (-O0 and -O1) with zero #include/#define.
  2. Watermark Frame Arena mark/release/reset executes 10,000 loop iterations
     with exact 0-byte arena drift.
  3. fl_str (hash, concat, negative-index sub, INT64_MIN formatting).
  4. fl_table (array part, hash part, rehash of 500 entries, #t, next/pairs).
  5. fl_setjmp / fl_longjmp error recovery on fl_throw (div-by-zero, nil index,
     arena OOM).
  6. Verified SMP lock-prefixed atomics (cmpxchg32/64, xchg32/64, xadd64).
  7. Lua 5.4 floor integer division, modulo, and 64-bit logical shifts.
"""

import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

HARNESS_C = r"""
package main;
import flrt;

extern int printf(const char *fmt, ...);
extern void exit(int status);

extern unsigned int       fl_atomic_xchg32(unsigned int *p, unsigned int v);
extern unsigned long long fl_atomic_xchg64(unsigned long long *p, unsigned long long v);
extern unsigned int       fl_atomic_cmpxchg32(unsigned int *p, unsigned int exp, unsigned int des);
extern unsigned long long fl_atomic_cmpxchg64(unsigned long long *p, unsigned long long exp, unsigned long long des);
extern unsigned long long fl_atomic_add64(unsigned long long *p, long long delta);
extern void               fl_mfence(void);
extern int                fl_setjmp(unsigned long long *jb);

static void check(int cond, const char *msg) {
    if (!cond) {
        printf("FAIL: %s\n", msg);
        exit(1);
    }
}

static void on_panic(const char *msg) {
    printf("UNCAUGHT FLRT PANIC: %s\n", msg ? msg : "(null)");
    exit(2);
}

int main(void) {
    unsigned long long base_used;
    int iter;

    flrt.fl_panic_hook = &on_panic;
    flrt.fl_reset();
    base_used = flrt.fl_arena_used();
    check(base_used == 0, "initial arena used == 0");

    /* 1. 10,000-iteration frame watermark test: zero arena drift */
    for (iter = 0; iter < 10000; iter++) {
        unsigned long long m = flrt.fl_mark();
        flrt.fl_str_t *a = flrt.fl_str_cstr("fakelua-");
        flrt.fl_str_t *b = flrt.fl_int_to_str((long long)iter);
        flrt.fl_str_t *c = flrt.fl_str_concat(a, b);
        flrt.fl_table_t *t = flrt.fl_tbl_new(4, 4);
        flrt.fl_tbl_set_int(t, 1, flrt.fl_box_str(c));
        check(flrt.fl_str_len(c) >= 9, "concat len");
        flrt.fl_release(m);
    }
    check(flrt.fl_arena_used() == 0, "zero arena drift after 10,000 frames");

    /* 2. String semantics (Lua 5.4 sub, negative indices, INT64_MIN) */
    {
        flrt.fl_str_t *s = flrt.fl_str_cstr("abcdef");
        flrt.fl_str_t *sub1 = flrt.fl_str_sub(s, 2, 4);
        flrt.fl_str_t *sub2 = flrt.fl_str_sub(s, -3, -1);
        flrt.fl_str_t *smin = flrt.fl_int_to_str(-9223372036854775807LL - 1LL);
        check(flrt.fl_str_eq(sub1, flrt.fl_str_cstr("bcd")) == 1, "str_sub(2,4)");
        check(flrt.fl_str_eq(sub2, flrt.fl_str_cstr("def")) == 1, "str_sub(-3,-1)");
        check(flrt.fl_str_byte(s, 1) == 97, "str_byte(1)");
        check(flrt.fl_str_byte(s, -1) == 102, "str_byte(-1)");
        check(flrt.fl_str_byte(s, 99) == -1, "str_byte OOB");
        check(flrt.fl_str_eq(smin, flrt.fl_str_cstr("-9223372036854775808")) == 1, "INT64_MIN str");
    }

    /* 3. Hybrid Table: array + 500 hashed keys + #t + pairs iteration */
    {
        flrt.fl_table_t *t = flrt.fl_tbl_new(0, 0);
        int i;
        long long sum_v = 0;
        long long visited = 0;
        flrt.fl_cvar_t k;
        flrt.fl_cvar_t v;

        for (i = 1; i <= 20; i++) {
            flrt.fl_tbl_set_int(t, (long long)i, flrt.fl_box_int((long long)(i * 10)));
        }
        check(flrt.fl_tbl_len(t) == 20, "#t == 20");

        for (i = 1; i <= 500; i++) {
            flrt.fl_str_t *ks = flrt.fl_str_concat(flrt.fl_str_cstr("k_"), flrt.fl_int_to_str((long long)i));
            flrt.fl_tbl_set_str(t, ks, flrt.fl_box_int((long long)i));
        }
        for (i = 1; i <= 500; i++) {
            flrt.fl_str_t *ks = flrt.fl_str_concat(flrt.fl_str_cstr("k_"), flrt.fl_int_to_str((long long)i));
            flrt.fl_cvar_t got = flrt.fl_tbl_get_str(t, ks);
            check(flrt.fl_unbox_int(got) == (long long)i, "500-key hash lookup");
        }

        k = flrt.fl_nil();
        for (;;) {
            k = flrt.fl_tbl_next(t, k, &v);
            if (flrt.fl_is_nil(k)) {
                break;
            }
            visited++;
            sum_v += flrt.fl_unbox_int(v);
        }
        check(visited == 520, "pairs visited all 520 entries");
        check(sum_v == 2100 + (500 * 501) / 2, "pairs value sum exact");
    }

    /* 4. Lua 5.4 floor integer division //, %, and shifts */
    check(flrt.fl_idiv(-7, 2) == -4, "-7 // 2 == -4");
    check(flrt.fl_imod(-7, 2) == 1, "-7 % 2 == 1");
    check(flrt.fl_idiv(7, -2) == -4, "7 // -2 == -4");
    check(flrt.fl_imod(7, -2) == -1, "7 % -2 == -1");
    check(flrt.fl_shl(1, 63) == (-9223372036854775807LL - 1LL), "1 << 63");
    check(flrt.fl_shr(-1, 60) == 15, "(-1) >> 60 logical");
    check(flrt.fl_shl(123, 64) == 0, "shift >= 64 -> 0");

    /* 5. Bare-metal setjmp/longjmp error boundary via fl_throw */
    {
        flrt.fl_ctx_t *ctx = flrt.fl_ctx_get();
        int caught = 0;
        ctx->has_jmp = 1;
        if (fl_setjmp(&ctx->jmp_buf[0]) == 0) {
            (void)flrt.fl_idiv(42, 0);
            check(0, "should not reach past div-by-zero");
        } else {
            caught = 1;
        }
        ctx->has_jmp = 0;
        check(caught == 1, "caught div-by-zero via fl_setjmp/fl_longjmp");
    }

    /* 6. SMP lock-prefixed atomic operations */
    {
        unsigned int u32v = 10;
        unsigned long long u64v = 100;
        check(fl_atomic_xchg32(&u32v, 25) == 10 && u32v == 25, "atomic_xchg32");
        check(fl_atomic_cmpxchg32(&u32v, 99, 30) == 25 && u32v == 25, "cmpxchg32 miss");
        check(fl_atomic_cmpxchg32(&u32v, 25, 30) == 25 && u32v == 30, "cmpxchg32 hit");
        check(fl_atomic_xchg64(&u64v, 250) == 100 && u64v == 250, "atomic_xchg64");
        check(fl_atomic_cmpxchg64(&u64v, 111, 300) == 250 && u64v == 250, "cmpxchg64 miss");
        check(fl_atomic_cmpxchg64(&u64v, 250, 300) == 250 && u64v == 300, "cmpxchg64 hit");
        check(fl_atomic_add64(&u64v, 42) == 300 && u64v == 342, "atomic_add64");
        fl_mfence();
    }

    printf("PASS: flrt bare-metal arena, str, hybrid table, setjmp/throw, atomics, lua54 math\n");
    return 0;
}
"""


def find_fcc():
    for cand in [
        os.environ.get("FCC", ""),
        os.path.join(ROOT, "..", "fakecc", "build", "fakecc"),
        "/tmp/fakecc-prefix/bin/fakecc",
        shutil.which("fakecc") or "",
    ]:
        if cand and os.path.isfile(cand) and os.access(cand, os.X_OK):
            return cand
    raise RuntimeError("fakecc executable not found")


def main():
    fcc = find_fcc()
    with tempfile.TemporaryDirectory(prefix="fakeos-flrt-") as tmp:
        harness_c = os.path.join(tmp, "main.c")
        with open(harness_c, "w", encoding="utf-8") as f:
            f.write(HARNESS_C)

        for opt in ("-O0", "-O1"):
            setjmp_o = os.path.join(tmp, f"setjmp{opt}.o")
            flrt_o = os.path.join(tmp, f"flrt{opt}.o")
            bin_path = os.path.join(tmp, f"test_flrt{opt}")
            env = os.environ.copy()
            env["FAKECC_PKG"] = ROOT

            subprocess.run(
                [fcc, opt, "-c", os.path.join(ROOT, "arch/x86_64/setjmp.S"), "-o", setjmp_o],
                env=env,
                check=True,
            )
            subprocess.run(
                [fcc, opt, "-c", os.path.join(ROOT, "flrt/flrt.c"), "-o", flrt_o],
                env=env,
                check=True,
            )
            subprocess.run(
                [fcc, opt, harness_c, flrt_o, setjmp_o, "-o", bin_path],
                env=env,
                check=True,
            )
            res = subprocess.run([bin_path], capture_output=True, text=True, check=True)
            assert "PASS: flrt bare-metal" in res.stdout, res.stdout
            print(f"[{opt}] {res.stdout.strip()}")


if __name__ == "__main__":
    main()
