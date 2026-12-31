#!/usr/bin/env python3
"""End-to-end 3-stage self-hosting fixed-point verification + language gate for `flc`.

Verifies:
  1. Stage 0 (host Lua 5.4 + flc_boot.lua) compiles flc/*.lua -> stage0/*.c -> stage1/flc ELF.
  2. Stage 1 (native static x86-64 ELF `stage1/flc`) recompiles flc/*.lua -> stage1/*.c -> stage2/flc ELF.
  3. Exact byte-for-byte fixed-point equality across all 6 generated .c files, .flsig, AND flc ELF!
  4. Tier-A (dynamic CVar, closures, upvalues, multi-return, pairs/ipairs, pcall, continue, arena)
     and Tier-B (--@sys zero-boxing bare-metal 64-bit functions, mem.bss, mem.r64/w64, bit.ult/udiv,
     atomics, hal.fn_ptr/call) execution tests.
  5. Strict fakelua negative semantic checks (undeclared local, arity mismatch, file-level stmt,
     float literal in --mode=kernel).
"""

import hashlib
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FLC_MODS = ["tok", "ast", "parser", "sema", "cgen", "main"]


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


def find_lua():
    for cand in [
        os.environ.get("LUA_BOOT", ""),
        "/usr/local/bin/lua",
        "/usr/bin/lua",
        shutil.which("lua") or "",
        shutil.which("lua5.4") or "",
    ]:
        if cand and os.path.isfile(cand) and os.access(cand, os.X_OK):
            return cand
    raise RuntimeError("lua executable not found for Stage-0 bootstrap")


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(65536)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def run_cmd(cmd, env=None, expect_ok=True):
    res = subprocess.run(cmd, env=env, capture_output=True, text=True)
    if expect_ok and res.returncode != 0:
        raise RuntimeError(
            f"command failed (rc={res.returncode}): {' '.join(cmd)}\n"
            f"stdout:\n{res.stdout}\nstderr:\n{res.stderr}"
        )
    return res


def compile_flc_tree(driver_prefix, out_dir, fcc, rt_objs):
    os.makedirs(out_dir, exist_ok=True)
    lua_srcs = [os.path.join(ROOT, "flc", f"{m}.lua") for m in FLC_MODS]
    sig_path = os.path.join(out_dir, "flc.flsig")

    run_cmd(driver_prefix + ["--scan"] + lua_srcs + ["-o", sig_path])

    c_objs = []
    env = os.environ.copy()
    env["FAKECC_PKG"] = ROOT

    for m in FLC_MODS:
        in_lua = os.path.join(ROOT, "flc", f"{m}.lua")
        out_c = os.path.join(out_dir, f"{m}.c")
        out_o = os.path.join(out_dir, f"{m}.o")
        extra = []
        if m == "main":
            extra = ["--entry", "--init-pkgs=tok,ast,parser,sema,cgen"]
        run_cmd(
            driver_prefix
            + ["--mode=user", f"--c-pkg=flc_{m}", "-I", sig_path]
            + extra
            + ["-c", in_lua, "-o", out_c]
        )
        run_cmd([fcc, "-O0", "-c", out_c, "-o", out_o], env=env)
        c_objs.append(out_o)

    bin_out = os.path.join(out_dir, "flc")
    run_cmd([fcc, "-O0"] + c_objs + rt_objs + ["-o", bin_out], env=env)
    return bin_out, sig_path


E2E_SYS_AND_DYN_LUA = r"""
package "main"

local SCRATCH = mem.bss(4096, 4096)
local MAGIC_CONST = 0xCAFEBABE12345678
--@var
local g_counter = 10

--@sys sys_add_mul(i64, i64, i64) -> i64
function sys_add_mul(a, b, c)
    local sum = 0
    for i = 1, c do
        if i == 2 then
            continue
        end
        sum = sum + (a + b) * i
    end
    g_counter = g_counter + sum
    return sum
end

--@sys sys_mem_and_unsigned() -> i64
function sys_mem_and_unsigned()
    ::assert_placeholder::
    if (SCRATCH & 4095) ~= 0 then
        return -1
    end
    mem.w64(SCRATCH, 0xFFFFFFFF80000000)
    mem.w64(SCRATCH + 8, 0x0000000000400000)
    local hi = mem.r64(SCRATCH)
    local lo = mem.r64(SCRATCH + 8)
    if bit.ult(hi, lo) ~= 0 then
        return -2
    end
    if bit.ugt(hi, lo) ~= 1 then
        return -3
    end
    if bit.udiv(0x8000000000000000, 2) ~= 0x4000000000000000 then
        return -4
    end
    local prev = mem.atomic_cmpxchg64(SCRATCH + 16, 0, 777)
    if prev ~= 0 or mem.r64(SCRATCH + 16) ~= 777 then
        return -5
    end
    return 100
end

local function make_adder(base)
    return function(x)
        base = base + x
        return base
    end
end

local function multi_pair(x)
    return x * 2, x * 3, "ok"
end

function main()
    -- 1. Tier-B @sys verification
    local r1 = sys_add_mul(3, 4, 4) -- i=1(7) + i=3(21) + i=4(28) = 56
    assert(r1 == 56, "sys_add_mul expected 56")
    assert(g_counter == 66, "g_counter expected 66")

    local fp = hal.fn_ptr(sys_add_mul)
    local r1b = hal.call3(fp, 2, 3, 3) -- i=1(5) + i=3(15) = 20
    assert(r1b == 20, "hal.call3 via fn_ptr expected 20")

    local r2 = sys_mem_and_unsigned()
    assert(r2 == 100, "sys_mem_and_unsigned expected 100, got " .. tostring(r2))
    assert(MAGIC_CONST == 0xCAFEBABE12345678, "64-bit unsigned hex constant")

    -- 2. Closures + mutable captured upvalues + multi-return + pcall + continue
    local acc = make_adder(10)
    assert(acc(5) == 15, "upvalue 1")
    assert(acc(7) == 22, "upvalue 2")

    local a, b, s = multi_pair(9)
    assert(a == 18 and b == 27 and s == "ok", "multi-return unpack")

    local ok, err = pcall(function()
        error("boom-42")
    end)
    assert(ok == false, "pcall catches error")
    local pos = string.find(err, "boom-42", 1, true)
    assert(pos ~= nil and pos >= 1, "error message preserved")

    -- 3. Watermark arena zero-drift loop
    local base_used = flrt.arena_used()
    for iter = 1, 500 do
        local m = flrt.mark()
        local t = { "alpha", "beta", tostring(iter) }
        local joined = table.concat(t, "-")
        assert(#joined >= 11, "joined len")
        flrt.release(m)
    end
    assert(flrt.arena_used() == base_used, "zero arena drift across 500 frames")

    print("PASS: flc Tier-A + Tier-B bare-metal e2e suite")
    return 0
end
"""


def main():
    fcc = find_fcc()
    lua = find_lua()
    env = os.environ.copy()
    env["FAKECC_PKG"] = ROOT

    with tempfile.TemporaryDirectory(prefix="fakeos-flc-boot-") as tmp:
        rt_dir = os.path.join(tmp, "rt")
        os.makedirs(rt_dir, exist_ok=True)
        setjmp_o = os.path.join(rt_dir, "setjmp.o")
        flrt_o = os.path.join(rt_dir, "flrt.o")
        flrt_os_o = os.path.join(rt_dir, "flrt_os.o")

        run_cmd([fcc, "-O0", "-c", os.path.join(ROOT, "arch/x86_64/setjmp.S"), "-o", setjmp_o], env=env)
        run_cmd([fcc, "-O0", "-c", os.path.join(ROOT, "flrt/flrt.c"), "-o", flrt_o], env=env)
        run_cmd([fcc, "-O0", "-c", os.path.join(ROOT, "flrt_os/flrt_os.c"), "-o", flrt_os_o], env=env)
        rt_objs = [flrt_o, flrt_os_o, setjmp_o]

        # Stage 0 -> Stage 1 native `flc`
        boot_script = os.path.join(ROOT, "tools", "flc_boot.lua")
        s0_dir = os.path.join(tmp, "stage0")
        flc_stage1, sig0 = compile_flc_tree([lua, boot_script], s0_dir, fcc, rt_objs)
        print(f"[stage0->stage1] built native flc: {os.path.getsize(flc_stage1)} bytes")

        # Stage 1 -> Stage 2 native `flc` (self-hosted!)
        s1_dir = os.path.join(tmp, "stage1")
        flc_stage2, sig1 = compile_flc_tree([flc_stage1], s1_dir, fcc, rt_objs)
        print(f"[stage1->stage2] self-hosted flc:  {os.path.getsize(flc_stage2)} bytes")

        # Fixed-point verification!
        assert sha256_file(sig0) == sha256_file(sig1), "flc.flsig differs between stage0 and stage1!"
        for m in FLC_MODS:
            c0 = os.path.join(s0_dir, f"{m}.c")
            c1 = os.path.join(s1_dir, f"{m}.c")
            if sha256_file(c0) != sha256_file(c1):
                raise AssertionError(f"fixed-point mismatch in generated {m}.c!")
        h1 = sha256_file(flc_stage1)
        h2 = sha256_file(flc_stage2)
        assert h1 == h2, f"flc binary mismatch: stage1={h1} vs stage2={h2}"
        print(f"[fixed-point] PASS: all 6 .c modules + flc ELF byte-identical (sha256={h2[:16]}...)")

        # End-to-end Tier-A + Tier-B test compiled by Stage-2 `flc`!
        e2e_lua = os.path.join(tmp, "e2e.lua")
        e2e_c = os.path.join(tmp, "e2e.c")
        e2e_bin = os.path.join(tmp, "e2e")
        with open(e2e_lua, "w", encoding="utf-8") as f:
            f.write(E2E_SYS_AND_DYN_LUA)
        run_cmd([flc_stage2, "--mode=user", "--entry", "-c", e2e_lua, "-o", e2e_c])
        run_cmd([fcc, "-O0", e2e_c] + rt_objs + ["-o", e2e_bin], env=env)
        res = run_cmd([e2e_bin])
        assert "PASS: flc Tier-A + Tier-B bare-metal e2e suite" in res.stdout, res.stdout

        # Negative semantic enforcement checks
        neg_cases = [
            ("undeclared_var", 'package "n"\nfunction f() return x end\n', "undeclared identifier 'x'"),
            ("strict_arity", 'package "n"\nlocal function g(a, b) return a end\nfunction f() return g(1) end\n', "argument count mismatch"),
            ("top_stmt", 'package "n"\nlocal x = 1\nx = 2\n', "file-level executable statements are forbidden"),
            ("kern_float", 'package "n"\nfunction f() local x = 1.5; return x end\n', "floating-point literal"),
            ("kern_fdiv", 'package "n"\nfunction f() return 4 / 2 end\n', "float division '/' is forbidden"),
        ]
        for name, bad_code, needle in neg_cases:
            bad_p = os.path.join(tmp, f"bad_{name}.lua")
            out_p = os.path.join(tmp, f"bad_{name}.c")
            with open(bad_p, "w", encoding="utf-8") as f:
                f.write(bad_code)
            r = run_cmd([flc_stage2, "--mode=kernel", "-c", bad_p, "-o", out_p], expect_ok=False)
            assert r.returncode != 0, f"expected {name} to fail compilation"
            assert needle in r.stderr, f"expected '{needle}' in stderr for {name}, got: {r.stderr}"

        print("PASS: flc 3-stage self-host fixed-point + Tier-A/Tier-B e2e + negative semantic gates")


if __name__ == "__main__":
    main()
