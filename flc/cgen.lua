package "cgen"

-- FNV-1a 32-bit hash matching `flrt.fl_hash_bytes` bit-for-bit.
local function fnv1a_32(s)
    local h = 2166136261
    local n = #s
    for i = 1, n do
        local b = string.byte(s, i)
        h = (((h ~ b) & 0xFFFFFFFF) * 16777619) & 0xFFFFFFFF
    end
    return h
end

local function format_i64_lit(ival)
    -- Avoid C signed literal overflow on INT64_MIN (-9223372036854775808) and high-bit hex.
    local min_i64 = (-9223372036854775807) - 1
    if ival == min_i64 then
        return "(-9223372036854775807LL - 1LL)"
    end
    if ival < 0 then
        return "(" .. tostring(ival) .. "LL)"
    end
    return tostring(ival) .. "LL"
end

local function escape_c_str(s)
    local parts = { "\"" }
    local np = 1
    local n = #s
    for i = 1, n do
        local b = string.byte(s, i)
        if b == 34 then
            np = np + 1; parts[np] = "\\\""
        elseif b == 92 then
            np = np + 1; parts[np] = "\\\\"
        elseif b == 10 then
            np = np + 1; parts[np] = "\\n"
        elseif b == 13 then
            np = np + 1; parts[np] = "\\r"
        elseif b == 9 then
            np = np + 1; parts[np] = "\\t"
        elseif b >= 32 and b <= 126 then
            np = np + 1; parts[np] = string.char(b)
        else
            local hi = (b >> 4) & 0xF
            local lo = b & 0xF
            local hc = hi < 10 and (48 + hi) or (87 + hi)
            local lc = lo < 10 and (48 + lo) or (87 + lo)
            -- Octal 3-digit escape is unambiguous in C even when followed by hex digits!
            local o2 = (b >> 6) & 7
            local o1 = (b >> 3) & 7
            local o0 = b & 7
            local _ = hc; local __ = lc
            np = np + 1
            parts[np] = "\\" .. string.char(48 + o2) .. string.char(48 + o1) .. string.char(48 + o0)
        end
    end
    np = np + 1
    parts[np] = "\""
    return table.concat(parts, "")
end

local function emit_line(buf, s)
    local n = #buf + 1
    buf[n] = s
end

-- Format parameter list for a `--@sys` C function declaration/definition
local function format_sys_params(ptypes, param_vars, is_vararg, with_names)
    if #ptypes == 0 and not is_vararg then
        return "void"
    end
    local out = {}
    local no = 0
    for i = 1, #ptypes do
        local ct = ast.ctype_to_c(ptypes[i])
        no = no + 1
        if with_names and param_vars and param_vars[i] then
            if ct == "void *" or ct == "const char *" then
                out[no] = ct .. param_vars[i].cname
            else
                out[no] = ct .. " " .. param_vars[i].cname
            end
        else
            out[no] = ct
        end
    end
    if is_vararg then
        no = no + 1
        out[no] = "..."
    end
    return table.concat(out, ", ")
end

local function format_sys_proto(ret_t, csym, ptypes, param_vars, is_vararg, is_static, is_extern, with_names)
    local pfx = ""
    if is_extern then
        pfx = "extern "
    elseif is_static then
        pfx = "static "
    end
    local rct = ast.ctype_to_c(ret_t)
    local sep = " "
    if rct == "void *" or rct == "const char *" then
        sep = ""
    end
    return pfx .. rct .. sep .. csym .. "(" .. format_sys_params(ptypes, param_vars, is_vararg, with_names) .. ")"
end

local function cast_sys_arg_to_ctype(expr_s, ptype)
    if ptype == "ptr" then
        return "(void *)(u64)(" .. expr_s .. ")"
    elseif ptype == "cstr" then
        return "(const char *)(u64)(" .. expr_s .. ")"
    end
    return "(" .. ast.ctype_to_c(ptype) .. ")(" .. expr_s .. ")"
end

local function cast_sys_ret_to_i64(expr_s, ret_t)
    if ret_t == "ptr" or ret_t == "cstr" or ret_t == "u64" then
        return "(i64)(u64)(" .. expr_s .. ")"
    end
    return "(i64)(" .. expr_s .. ")"
end

function generate(chunk, sctx, opts)
    local c_pkg = opts.c_pkg or chunk.pkg
    local is_kernel = (opts.mode == "kernel")
    local is_entry = (opts.is_entry == true)
    local init_pkgs = opts.init_pkgs or {}

    local G = {
        pkg = chunk.pkg,
        c_pkg = c_pkg,
        is_kernel = is_kernel,
        sctx = sctx,
        str_map = {},    -- literal -> id
        str_list = {},   -- id -> literal
        nstrs = 0,
        hal_syms = {},   -- symbol_name -> true
        tmp_id = 0,
        lbl_id = 0,
    }

    local function new_tmp()
        G.tmp_id = G.tmp_id + 1
        return "_t" .. tostring(G.tmp_id)
    end

    local function new_lbl(prefix)
        G.lbl_id = G.lbl_id + 1
        return "_L_" .. prefix .. "_" .. tostring(G.lbl_id)
    end

    local function intern_ro_str(s)
        if #s == 0 then
            return nil -- empty string uses `flrt.fl_str_empty()`
        end
        local id = G.str_map[s]
        if not id then
            G.nstrs = G.nstrs + 1
            id = G.nstrs
            G.str_map[s] = id
            G.str_list[id] = s
        end
        return "_fls_" .. tostring(id)
    end

    local function ro_str_ptr_expr(s)
        local sym = intern_ro_str(s)
        if not sym then
            return "flrt.fl_str_empty()"
        end
        return "((fl_str_t *)&" .. sym .. ")"
    end

    local function ro_str_cvar_expr(s)
        local sym = intern_ro_str(s)
        if not sym then
            return "flrt.fl_box_str(flrt.fl_str_empty())"
        end
        return "flrt.fl_box_rostr(&" .. sym .. ")"
    end

    local function bss_addr_expr(v)
        local al = v.bss_align or 16
        if al <= 8 then
            return "((u64)&" .. v.csym .. "[0])"
        end
        return "((((u64)&" .. v.csym .. "[0]) + " .. tostring(al - 1) .. "ULL) & ~" .. tostring(al - 1) .. "ULL)"
    end

    -- Determine which top_vars use raw scalar `static i64` storage (`use_raw_i64`):
    -- Any `top_var` initialized to an integer literal (or empty `local x` -> 0)!
    for i = 1, #chunk.decls do
        local d = chunk.decls[i]
        if d.tag == "TopVars" and not d.is_bss then
            for ni = 1, #d.var_infos do
                local vi = d.var_infos[ni]
                local r = d.rhs[ni]
                if r == nil or r.tag == "Int" then
                    vi.use_raw_i64 = true
                    vi.init_i64 = (r and r.ival) or 0
                elseif r.tag == "UnOp" and r.op == "-" and r.expr.tag == "Int" then
                    vi.use_raw_i64 = true
                    vi.init_i64 = 0 - r.expr.ival
                end
            end
        end
    end

    -- =========================================================================
    -- TIER-B (`--@sys`) Unboxed Bare-Metal Code Generator
    -- =========================================================================
    local SB = {}

    local function emit_sys_builtin(blk, bname, args)
        if bname == "flrt.mark" then return "(i64)flrt.fl_mark()"
        elseif bname == "flrt.release" then
            emit_line(blk, "flrt.fl_release((u64)(" .. SB.expr(blk, args[1]) .. "));")
            return "0LL"
        elseif bname == "flrt.reset" then
            emit_line(blk, "flrt.fl_reset();")
            return "0LL"
        elseif bname == "flrt.arena_used" then return "(i64)flrt.fl_arena_used()"
        elseif bname == "mem.cstr" then
            return "(i64)(u64)" .. escape_c_str(args[1].val)
        elseif bname == "mem.r8"  then return "(i64)flrt.fl_r8((u64)(" .. SB.expr(blk, args[1]) .. "))"
        elseif bname == "mem.r16" then return "(i64)flrt.fl_r16((u64)(" .. SB.expr(blk, args[1]) .. "))"
        elseif bname == "mem.r32" then return "(i64)flrt.fl_r32((u64)(" .. SB.expr(blk, args[1]) .. "))"
        elseif bname == "mem.r64" then return "(i64)flrt.fl_r64((u64)(" .. SB.expr(blk, args[1]) .. "))"
        elseif bname == "mem.s8"  then return "flrt.fl_s8((u64)(" .. SB.expr(blk, args[1]) .. "))"
        elseif bname == "mem.s16" then return "flrt.fl_s16((u64)(" .. SB.expr(blk, args[1]) .. "))"
        elseif bname == "mem.s32" then return "flrt.fl_s32((u64)(" .. SB.expr(blk, args[1]) .. "))"
        elseif bname == "mem.w8" then
            local a = SB.expr(blk, args[1]); local v = SB.expr(blk, args[2])
            emit_line(blk, "flrt.fl_w8((u64)(" .. a .. "), (u64)(" .. v .. "));")
            return "0LL"
        elseif bname == "mem.w16" then
            local a = SB.expr(blk, args[1]); local v = SB.expr(blk, args[2])
            emit_line(blk, "flrt.fl_w16((u64)(" .. a .. "), (u64)(" .. v .. "));")
            return "0LL"
        elseif bname == "mem.w32" then
            local a = SB.expr(blk, args[1]); local v = SB.expr(blk, args[2])
            emit_line(blk, "flrt.fl_w32((u64)(" .. a .. "), (u64)(" .. v .. "));")
            return "0LL"
        elseif bname == "mem.w64" then
            local a = SB.expr(blk, args[1]); local v = SB.expr(blk, args[2])
            emit_line(blk, "flrt.fl_w64((u64)(" .. a .. "), (u64)(" .. v .. "));")
            return "0LL"
        elseif bname == "mem.vr8"  then return "(i64)flrt.fl_vr8((u64)(" .. SB.expr(blk, args[1]) .. "))"
        elseif bname == "mem.vr16" then return "(i64)flrt.fl_vr16((u64)(" .. SB.expr(blk, args[1]) .. "))"
        elseif bname == "mem.vr32" then return "(i64)flrt.fl_vr32((u64)(" .. SB.expr(blk, args[1]) .. "))"
        elseif bname == "mem.vr64" then return "(i64)flrt.fl_vr64((u64)(" .. SB.expr(blk, args[1]) .. "))"
        elseif bname == "mem.vw8" then
            local a = SB.expr(blk, args[1]); local v = SB.expr(blk, args[2])
            emit_line(blk, "flrt.fl_vw8((u64)(" .. a .. "), (u64)(" .. v .. "));")
            return "0LL"
        elseif bname == "mem.vw16" then
            local a = SB.expr(blk, args[1]); local v = SB.expr(blk, args[2])
            emit_line(blk, "flrt.fl_vw16((u64)(" .. a .. "), (u64)(" .. v .. "));")
            return "0LL"
        elseif bname == "mem.vw32" then
            local a = SB.expr(blk, args[1]); local v = SB.expr(blk, args[2])
            emit_line(blk, "flrt.fl_vw32((u64)(" .. a .. "), (u64)(" .. v .. "));")
            return "0LL"
        elseif bname == "mem.vw64" then
            local a = SB.expr(blk, args[1]); local v = SB.expr(blk, args[2])
            emit_line(blk, "flrt.fl_vw64((u64)(" .. a .. "), (u64)(" .. v .. "));")
            return "0LL"
        elseif bname == "mem.copy" then
            local d = SB.expr(blk, args[1]); local s = SB.expr(blk, args[2]); local n = SB.expr(blk, args[3])
            emit_line(blk, "flrt.fl_memcpy((u64)(" .. d .. "), (u64)(" .. s .. "), (u64)(" .. n .. "));")
            return "0LL"
        elseif bname == "mem.move" then
            local d = SB.expr(blk, args[1]); local s = SB.expr(blk, args[2]); local n = SB.expr(blk, args[3])
            emit_line(blk, "flrt.fl_memmove((u64)(" .. d .. "), (u64)(" .. s .. "), (u64)(" .. n .. "));")
            return "0LL"
        elseif bname == "mem.fill" then
            local d = SB.expr(blk, args[1]); local b = SB.expr(blk, args[2]); local n = SB.expr(blk, args[3])
            emit_line(blk, "flrt.fl_memset((u64)(" .. d .. "), (i64)(" .. b .. "), (u64)(" .. n .. "));")
            return "0LL"
        elseif bname == "mem.cmp" then
            local a = SB.expr(blk, args[1]); local b = SB.expr(blk, args[2]); local n = SB.expr(blk, args[3])
            return "flrt.fl_memcmp((u64)(" .. a .. "), (u64)(" .. b .. "), (u64)(" .. n .. "))"
        elseif bname == "mem.atomic_xchg32" then
            local a = SB.expr(blk, args[1]); local v = SB.expr(blk, args[2])
            return "(i64)fl_atomic_xchg32((u32 *)(u64)(" .. a .. "), (u32)(" .. v .. "))"
        elseif bname == "mem.atomic_xchg64" then
            local a = SB.expr(blk, args[1]); local v = SB.expr(blk, args[2])
            return "(i64)fl_atomic_xchg64((u64 *)(u64)(" .. a .. "), (u64)(" .. v .. "))"
        elseif bname == "mem.atomic_cmpxchg32" then
            local a = SB.expr(blk, args[1]); local ex = SB.expr(blk, args[2]); local de = SB.expr(blk, args[3])
            return "(i64)fl_atomic_cmpxchg32((u32 *)(u64)(" .. a .. "), (u32)(" .. ex .. "), (u32)(" .. de .. "))"
        elseif bname == "mem.atomic_cmpxchg64" then
            local a = SB.expr(blk, args[1]); local ex = SB.expr(blk, args[2]); local de = SB.expr(blk, args[3])
            return "(i64)fl_atomic_cmpxchg64((u64 *)(u64)(" .. a .. "), (u64)(" .. ex .. "), (u64)(" .. de .. "))"
        elseif bname == "mem.atomic_add64" then
            local a = SB.expr(blk, args[1]); local d = SB.expr(blk, args[2])
            return "(i64)fl_atomic_add64((u64 *)(u64)(" .. a .. "), (i64)(" .. d .. "))"
        elseif bname == "mem.mfence" then
            emit_line(blk, "fl_mfence();")
            return "0LL"
        elseif bname == "bit.ult"  then return "(((u64)(" .. SB.expr(blk, args[1]) .. ") < (u64)(" .. SB.expr(blk, args[2]) .. ")) ? 1LL : 0LL)"
        elseif bname == "bit.ule"  then return "(((u64)(" .. SB.expr(blk, args[1]) .. ") <= (u64)(" .. SB.expr(blk, args[2]) .. ")) ? 1LL : 0LL)"
        elseif bname == "bit.ugt"  then return "(((u64)(" .. SB.expr(blk, args[1]) .. ") > (u64)(" .. SB.expr(blk, args[2]) .. ")) ? 1LL : 0LL)"
        elseif bname == "bit.uge"  then return "(((u64)(" .. SB.expr(blk, args[1]) .. ") >= (u64)(" .. SB.expr(blk, args[2]) .. ")) ? 1LL : 0LL)"
        elseif bname == "bit.udiv" then return "(i64)((u64)(" .. SB.expr(blk, args[1]) .. ") / (u64)(" .. SB.expr(blk, args[2]) .. "))"
        elseif bname == "bit.umod" then return "(i64)((u64)(" .. SB.expr(blk, args[1]) .. ") % (u64)(" .. SB.expr(blk, args[2]) .. "))"
        elseif bname == "bit.shl"  then return "flrt.fl_shl(" .. SB.expr(blk, args[1]) .. ", " .. SB.expr(blk, args[2]) .. ")"
        elseif bname == "bit.shr"  then return "flrt.fl_shr(" .. SB.expr(blk, args[1]) .. ", " .. SB.expr(blk, args[2]) .. ")"
        elseif bname == "bit.ashr" then return "((i64)(" .. SB.expr(blk, args[1]) .. ") >> (u64)((" .. SB.expr(blk, args[2]) .. ") & 63LL))"
        elseif bname == "bit.u8"   then return "(i64)(u8)(" .. SB.expr(blk, args[1]) .. ")"
        elseif bname == "bit.u16"  then return "(i64)(u16)(" .. SB.expr(blk, args[1]) .. ")"
        elseif bname == "bit.u32"  then return "(i64)(u32)(" .. SB.expr(blk, args[1]) .. ")"
        elseif bname == "bit.i8"   then return "(i64)(i8)(" .. SB.expr(blk, args[1]) .. ")"
        elseif bname == "bit.i16"  then return "(i64)(i16)(" .. SB.expr(blk, args[1]) .. ")"
        elseif bname == "bit.i32"  then return "(i64)(i32)(" .. SB.expr(blk, args[1]) .. ")"
        elseif bname == "hal.sym" then
            local sym = args[1].val
            if not G.sctx.c_vars[sym] and not G.sctx.extern_fns[sym] then
                G.hal_syms[sym] = true
            end
            return "(i64)(u64)&" .. sym
        elseif string.sub(bname, 1, 8) == "hal.call" or string.sub(bname, 1, 9) == "hal.vcall" then
            local is_void = (string.sub(bname, 1, 9) == "hal.vcall")
            local fp_e = SB.expr(blk, args[1])
            local c_args = {}
            local p_sigs = {}
            for i = 2, #args do
                c_args[i - 1] = "(i64)(" .. SB.expr(blk, args[i]) .. ")"
                p_sigs[i - 1] = "i64"
            end
            local sig_p = (#p_sigs == 0) and "void" or table.concat(p_sigs, ", ")
            if is_void then
                emit_line(blk, "((void (*)(" .. sig_p .. "))(u64)(" .. fp_e .. "))(" .. table.concat(c_args, ", ") .. ");")
                return "0LL"
            end
            local t = new_tmp()
            emit_line(blk, "i64 " .. t .. " = ((i64 (*)(" .. sig_p .. "))(u64)(" .. fp_e .. "))(" .. table.concat(c_args, ", ") .. ");")
            return t
        elseif string.sub(bname, 1, 8) == "sys.call" then
            local c_args = {}
            for i = 1, #args do
                c_args[i] = "(long)(" .. SB.expr(blk, args[i]) .. ")"
            end
            local t = new_tmp()
            emit_line(blk, "i64 " .. t .. " = (i64)__syscall(" .. table.concat(c_args, ", ") .. ");")
            return t
        end
        error("unimplemented sys builtin '" .. bname .. "'")
    end

    local function emit_sys_direct_call(blk, csym, ptypes, ret_t, is_vararg, args)
        local c_args = {}
        for i = 1, #args do
            local ae = SB.expr(blk, args[i])
            if i <= #ptypes then
                c_args[i] = cast_sys_arg_to_ctype(ae, ptypes[i])
            else
                c_args[i] = ae
            end
        end
        local call_s = csym .. "(" .. table.concat(c_args, ", ") .. ")"
        if ret_t == "void" then
            emit_line(blk, call_s .. ";")
            return "0LL"
        end
        local t = new_tmp()
        emit_line(blk, "i64 " .. t .. " = " .. cast_sys_ret_to_i64(call_s, ret_t) .. ";")
        return t
    end

    SB.expr = function(blk, e)
        local tag = e.tag
        if tag == "Nil" then return "0LL"
        elseif tag == "Bool" then return e.val and "1LL" or "0LL"
        elseif tag == "Int" then return format_i64_lit(e.ival)
        elseif tag == "Str" then return "(i64)(u64)" .. escape_c_str(e.val)
        elseif tag == "Paren" then return "(" .. SB.expr(blk, e.expr) .. ")"
        elseif tag == "Var" then
            local v = e.resolved_var
            if v.kind == "bss_buf" then
                return "(i64)" .. bss_addr_expr(v)
            elseif v.kind == "export_bss" then
                return "(i64)(u64)&" .. v.csym .. "[0]"
            elseif v.kind == "extern_var" or v.kind == "export_var" then
                return cast_sys_ret_to_i64(v.csym, v.c_meta.vtype)
            elseif v.kind == "top_var" then
                if v.use_raw_i64 then
                    return v.cname
                end
                return "flrt.fl_unbox_int(" .. v.cname .. ")"
            elseif v.kind == "param" then
                return cast_sys_ret_to_i64(v.cname, v.ptype)
            end
            return v.cname
        elseif tag == "UnOp" then
            local x = SB.expr(blk, e.expr)
            if e.op == "-" then return "(i64)(0ULL - (u64)(" .. x .. "))"
            elseif e.op == "~" then return "(~(" .. x .. "))"
            elseif e.op == "not" then return "((" .. x .. ") == 0 ? 1LL : 0LL)"
            end
        elseif tag == "BinOp" then
            local op = e.op
            if op == "and" then
                local t = new_tmp()
                local l = SB.expr(blk, e.lhs)
                emit_line(blk, "i64 " .. t .. " = 0LL;")
                emit_line(blk, "if ((" .. l .. ") != 0) {")
                local r = SB.expr(blk, e.rhs)
                emit_line(blk, "    " .. t .. " = (" .. r .. ");")
                emit_line(blk, "}")
                return t
            elseif op == "or" then
                local t = new_tmp()
                local l = SB.expr(blk, e.lhs)
                emit_line(blk, "i64 " .. t .. " = (" .. l .. ");")
                emit_line(blk, "if (" .. t .. " == 0) {")
                local r = SB.expr(blk, e.rhs)
                emit_line(blk, "    " .. t .. " = (" .. r .. ");")
                emit_line(blk, "}")
                return t
            end
            local l = SB.expr(blk, e.lhs)
            local r = SB.expr(blk, e.rhs)
            if op == "+" then return "(i64)((u64)(" .. l .. ") + (u64)(" .. r .. "))"
            elseif op == "-" then return "(i64)((u64)(" .. l .. ") - (u64)(" .. r .. "))"
            elseif op == "*" then return "(i64)((u64)(" .. l .. ") * (u64)(" .. r .. "))"
            elseif op == "//" or op == "/" then return "((i64)(" .. l .. ") / (i64)(" .. r .. "))"
            elseif op == "%" then return "((i64)(" .. l .. ") % (i64)(" .. r .. "))"
            elseif op == "&" then return "((" .. l .. ") & (" .. r .. "))"
            elseif op == "|" then return "((" .. l .. ") | (" .. r .. "))"
            elseif op == "~" then return "((" .. l .. ") ^ (" .. r .. "))"
            elseif op == "<<" then return "flrt.fl_shl(" .. l .. ", " .. r .. ")"
            elseif op == ">>" then return "flrt.fl_shr(" .. l .. ", " .. r .. ")"
            elseif op == "==" then return "(((" .. l .. ") == (" .. r .. ")) ? 1LL : 0LL)"
            elseif op == "~=" then return "(((" .. l .. ") != (" .. r .. ")) ? 1LL : 0LL)"
            elseif op == "<"  then return "(((i64)(" .. l .. ") < (i64)(" .. r .. ")) ? 1LL : 0LL)"
            elseif op == "<=" then return "(((i64)(" .. l .. ") <= (i64)(" .. r .. ")) ? 1LL : 0LL)"
            elseif op == ">"  then return "(((i64)(" .. l .. ") > (i64)(" .. r .. ")) ? 1LL : 0LL)"
            elseif op == ">=" then return "(((i64)(" .. l .. ") >= (i64)(" .. r .. ")) ? 1LL : 0LL)"
            end
        elseif tag == "Call" then
            if e.call_kind == "pkg_builtin" then
                if e.builtin_name == "hal.fn_ptr" then
                    return "(i64)(u64)&" .. e.fn_ptr_sym
                end
                return emit_sys_builtin(blk, e.builtin_name, e.args)
            elseif e.call_kind == "extern_fn" then
                local s = e.extern_sig
                return emit_sys_direct_call(blk, s.cname, s.ptypes, s.ret_t, s.is_vararg, e.args)
            elseif e.call_kind == "direct_fn" then
                local tv = e.target_var
                if tv.tier == "sys" then
                    return emit_sys_direct_call(blk, tv.csym, tv.sys_sig.ptypes, tv.sys_sig.ret_t, tv.is_vararg, e.args)
                end
                -- Bridge Tier-B -> Tier-A Lua function
                local c_args = {}
                for i = 1, #e.args do
                    c_args[i] = "flrt.fl_box_int(" .. SB.expr(blk, e.args[i]) .. ")"
                end
                local t = new_tmp()
                emit_line(blk, "i64 " .. t .. " = flrt.fl_unbox_int(" .. tv.csym .. "(" .. table.concat(c_args, ", ") .. "));")
                return t
            elseif e.call_kind == "ext_pkg_fn" then
                local sig = e.ext_sig
                if sig.tier == "sys" then
                    return emit_sys_direct_call(blk, sig.csym, sig.ptypes, sig.ret_t, sig.is_vararg, e.args)
                end
                local c_args = {}
                for i = 1, #e.args do
                    c_args[i] = "flrt.fl_box_int(" .. SB.expr(blk, e.args[i]) .. ")"
                end
                local t = new_tmp()
                emit_line(blk, "i64 " .. t .. " = flrt.fl_unbox_int(" .. sig.csym .. "(" .. table.concat(c_args, ", ") .. "));")
                return t
            end
        end
        error("unsupported expression '" .. tostring(tag) .. "' in --@sys function")
    end

    SB.block = function(blk, stmts, ret_t, cont_lbl, brk_lbl)
        for i = 1, #stmts do
            local s = stmts[i]
            local st = s.tag
            if st == "LocalVars" then
                local rvals = {}
                for ri = 1, #s.rhs do
                    rvals[ri] = SB.expr(blk, s.rhs[ri])
                end
                for ni = 1, #s.var_infos do
                    local vi = s.var_infos[ni]
                    local init_e = rvals[ni] or "0LL"
                    emit_line(blk, "i64 " .. vi.cname .. " = " .. init_e .. ";")
                end
            elseif st == "Assign" then
                local rvals = {}
                for ri = 1, #s.rhs do
                    rvals[ri] = SB.expr(blk, s.rhs[ri])
                end
                for li = 1, #s.lhs do
                    local lv = s.lhs[li]
                    local v = lv.resolved_var
                    local rv = rvals[li] or "0LL"
                    if v.kind == "extern_var" or v.kind == "export_var" then
                        emit_line(blk, v.csym .. " = " .. cast_sys_arg_to_ctype(rv, v.c_meta.vtype) .. ";")
                    elseif v.kind == "param" then
                        emit_line(blk, v.cname .. " = " .. cast_sys_arg_to_ctype(rv, v.ptype) .. ";")
                    elseif v.kind == "top_var" and not v.use_raw_i64 then
                        emit_line(blk, v.cname .. " = flrt.fl_box_int(" .. rv .. ");")
                    else
                        emit_line(blk, v.cname .. " = " .. rv .. ";")
                    end
                end
            elseif st == "CallStmt" then
                local ce = SB.expr(blk, s.call)
                emit_line(blk, "(void)(" .. ce .. ");")
            elseif st == "If" then
                local end_if = new_lbl("endif")
                for bi = 1, #s.branches do
                    local br = s.branches[bi]
                    local ce = SB.expr(blk, br.cond)
                    emit_line(blk, "if ((" .. ce .. ") != 0) {")
                    SB.block(blk, br.body, ret_t, cont_lbl, brk_lbl)
                    emit_line(blk, "goto " .. end_if .. ";")
                    emit_line(blk, "}")
                end
                if s.else_body then
                    emit_line(blk, "{")
                    SB.block(blk, s.else_body, ret_t, cont_lbl, brk_lbl)
                    emit_line(blk, "}")
                end
                emit_line(blk, end_if .. ": ;")
            elseif st == "While" then
                local l_top = new_lbl("wtop")
                local l_end = new_lbl("wend")
                emit_line(blk, l_top .. ": ;")
                local ce = SB.expr(blk, s.cond)
                emit_line(blk, "if ((" .. ce .. ") == 0) goto " .. l_end .. ";")
                emit_line(blk, "{")
                SB.block(blk, s.body, ret_t, l_top, l_end)
                emit_line(blk, "}")
                emit_line(blk, "goto " .. l_top .. ";")
                emit_line(blk, l_end .. ": ;")
            elseif st == "Repeat" then
                local l_top = new_lbl("rtop")
                local l_cont = new_lbl("rcont")
                local l_end = new_lbl("rend")
                emit_line(blk, "{")
                emit_line(blk, l_top .. ": ;")
                SB.block(blk, s.body, ret_t, l_cont, l_end)
                emit_line(blk, l_cont .. ": ;")
                local ce = SB.expr(blk, s.cond)
                emit_line(blk, "if ((" .. ce .. ") == 0) goto " .. l_top .. ";")
                emit_line(blk, "}")
                emit_line(blk, l_end .. ": ;")
            elseif st == "ForNum" then
                local l_top = new_lbl("ftop")
                local l_step = new_lbl("fstep")
                local l_end = new_lbl("fend")
                local v_init = SB.expr(blk, s.start_e)
                local v_stop = SB.expr(blk, s.stop_e)
                local v_step = s.step_e and SB.expr(blk, s.step_e) or "1LL"
                local t_cur = new_tmp()
                local t_lim = new_tmp()
                local t_stp = new_tmp()
                emit_line(blk, "{")
                emit_line(blk, "i64 " .. t_cur .. " = " .. v_init .. ";")
                emit_line(blk, "i64 " .. t_lim .. " = " .. v_stop .. ";")
                emit_line(blk, "i64 " .. t_stp .. " = " .. v_step .. ";")
                emit_line(blk, l_top .. ": ;")
                emit_line(blk, "if ((" .. t_stp .. " > 0 && " .. t_cur .. " > " .. t_lim .. ") || (" .. t_stp .. " <= 0 && " .. t_cur .. " < " .. t_lim .. ")) goto " .. l_end .. ";")
                emit_line(blk, "{")
                emit_line(blk, "i64 " .. s.var_info.cname .. " = " .. t_cur .. ";")
                SB.block(blk, s.body, ret_t, l_step, l_end)
                emit_line(blk, "}")
                emit_line(blk, l_step .. ": ;")
                emit_line(blk, t_cur .. " = (i64)((u64)" .. t_cur .. " + (u64)" .. t_stp .. ");")
                emit_line(blk, "goto " .. l_top .. ";")
                emit_line(blk, l_end .. ": ;")
                emit_line(blk, "}")
            elseif st == "Do" then
                emit_line(blk, "{")
                SB.block(blk, s.body, ret_t, cont_lbl, brk_lbl)
                emit_line(blk, "}")
            elseif st == "Break" then
                emit_line(blk, "goto " .. brk_lbl .. ";")
            elseif st == "Continue" then
                emit_line(blk, "goto " .. cont_lbl .. ";")
            elseif st == "Label" then
                emit_line(blk, "fllbl_" .. s.name .. ": ;")
            elseif st == "Goto" then
                emit_line(blk, "goto fllbl_" .. s.name .. ";")
            elseif st == "Return" then
                if ret_t == "void" then
                    if #s.vals >= 1 then
                        local _ = SB.expr(blk, s.vals[1])
                    end
                    emit_line(blk, "return;")
                else
                    local rv = (#s.vals >= 1) and SB.expr(blk, s.vals[1]) or "0LL"
                    emit_line(blk, "return " .. cast_sys_arg_to_ctype(rv, ret_t) .. ";")
                end
            end
        end
    end

    -- =========================================================================
    -- TIER-A (`fl_cvar_t`) Dynamic Fakelua Code Generator
    -- =========================================================================
    local DA = {}

    local function var_read_cvar(fn_node, v)
        if v.kind == "bss_buf" then
            return "flrt.fl_box_int((i64)" .. bss_addr_expr(v) .. ")"
        elseif v.kind == "export_bss" then
            return "flrt.fl_box_int((i64)(u64)&" .. v.csym .. "[0])"
        elseif v.kind == "extern_var" or v.kind == "export_var" then
            return "flrt.fl_box_int(" .. cast_sys_ret_to_i64(v.csym, v.c_meta.vtype) .. ")"
        elseif v.kind == "top_var" then
            if v.use_raw_i64 then
                return "flrt.fl_box_int(" .. v.cname .. ")"
            end
            return v.cname
        elseif v.kind == "top_func" then
            if v.tier == "lua" then
                return "flrt.fl_box_closure(flrt.fl_closure_new((void *)&" .. v.csym .. "_tramp, 0, " .. tostring(v.arity) .. ", " .. (v.is_vararg and "1" or "0") .. "))"
            end
        end
        if fn_node and fn_node.upval_map and fn_node.upval_map[v.vid] then
            local idx0 = fn_node.upval_map[v.vid] - 1
            return "(*_upv[" .. tostring(idx0) .. "])"
        end
        if v.captured then
            return "(*" .. v.cname .. ")"
        end
        return v.cname
    end

    local function emit_var_write_cvar(blk, fn_node, v, val_expr)
        if v.kind == "extern_var" or v.kind == "export_var" then
            emit_line(blk, v.csym .. " = " .. cast_sys_arg_to_ctype("flrt.fl_unbox_int(" .. val_expr .. ")", v.c_meta.vtype) .. ";")
            return
        elseif v.kind == "top_var" and v.use_raw_i64 then
            emit_line(blk, v.cname .. " = flrt.fl_unbox_int(" .. val_expr .. ");")
            return
        end
        if fn_node and fn_node.upval_map and fn_node.upval_map[v.vid] then
            local idx0 = fn_node.upval_map[v.vid] - 1
            emit_line(blk, "*_upv[" .. tostring(idx0) .. "] = flrt.fl_first(" .. val_expr .. ");")
            return
        end
        if v.captured then
            emit_line(blk, "*" .. v.cname .. " = flrt.fl_first(" .. val_expr .. ");")
            return
        end
        emit_line(blk, v.cname .. " = flrt.fl_first(" .. val_expr .. ");")
    end

    local function unbox_arg_for_sys(blk, fn_node, arg_e, ptype)
        local cv = DA.expr(blk, fn_node, arg_e, false)
        if ptype == "cstr" then
            return "flrt.fl_str_data(flrt.fl_unbox_str(" .. cv .. "))"
        elseif ptype == "ptr" then
            return "(void *)(u64)flrt.fl_unbox_int(" .. cv .. ")"
        end
        return "(" .. ast.ctype_to_c(ptype) .. ")flrt.fl_unbox_int(" .. cv .. ")"
    end

    local function emit_dyn_call_to_sys(blk, fn_node, csym, ptypes, ret_t, args)
        local c_args = {}
        for i = 1, #args do
            if i <= #ptypes then
                c_args[i] = unbox_arg_for_sys(blk, fn_node, args[i], ptypes[i])
            else
                c_args[i] = "flrt.fl_unbox_int(" .. DA.expr(blk, fn_node, args[i], false) .. ")"
            end
        end
        local call_s = csym .. "(" .. table.concat(c_args, ", ") .. ")"
        if ret_t == "void" then
            emit_line(blk, call_s .. ";")
            return "flrt.fl_nil()"
        elseif ret_t == "cstr" then
            local t = new_tmp()
            emit_line(blk, "fl_cvar_t " .. t .. " = flrt.fl_box_str(flrt.fl_str_cstr(" .. call_s .. "));")
            return t
        end
        local t = new_tmp()
        emit_line(blk, "fl_cvar_t " .. t .. " = flrt.fl_box_int(" .. cast_sys_ret_to_i64(call_s, ret_t) .. ");")
        return t
    end

    -- Evaluate argument list into a temporary `fl_cvar_t` array (expanding trailing multi/vararg!).
    local function emit_arg_array(blk, fn_node, args)
        local n = #args
        if n == 0 then
            return "(fl_cvar_t *)0", "0"
        end
        local last = args[n]
        local last_may_multi = (last.tag == "Vararg" or last.tag == "Call" or last.tag == "MethodCall")
        if not last_may_multi then
            local arr = new_tmp()
            emit_line(blk, "fl_cvar_t " .. arr .. "[" .. tostring(n) .. "];")
            for i = 1, n do
                emit_line(blk, arr .. "[" .. tostring(i - 1) .. "] = " .. DA.expr(blk, fn_node, args[i], false) .. ";")
            end
            return "&" .. arr .. "[0]", tostring(n)
        end

        -- Dynamic expansion when the final argument may yield 0..k values (Vararg or multi-return call).
        local fixed_vals = {}
        for i = 1, n - 1 do
            fixed_vals[i] = DA.expr(blk, fn_node, args[i], false)
        end
        local tail_v = DA.expr(blk, fn_node, last, true)
        local t_cnt = new_tmp()
        local t_arr = new_tmp()
        emit_line(blk, "i32 " .. t_cnt .. " = " .. tostring(n - 1) .. ";")
        emit_line(blk, "if (flrt.fl_is_multi(" .. tail_v .. ")) {")
        emit_line(blk, "    const fl_multi_t *_m = flrt.fl_as_multi(" .. tail_v .. ");")
        emit_line(blk, "    " .. t_cnt .. " += (_m ? _m->count : 0);")
        emit_line(blk, "} else {")
        emit_line(blk, "    " .. t_cnt .. " += 1;")
        emit_line(blk, "}")
        emit_line(blk, "fl_cvar_t *" .. t_arr .. " = (fl_cvar_t *)flrt.fl_alloc((u64)(" .. t_cnt .. " > 0 ? " .. t_cnt .. " : 1) * sizeof(fl_cvar_t));")
        for i = 1, n - 1 do
            emit_line(blk, t_arr .. "[" .. tostring(i - 1) .. "] = " .. fixed_vals[i] .. ";")
        end
        emit_line(blk, "if (flrt.fl_is_multi(" .. tail_v .. ")) {")
        emit_line(blk, "    const fl_multi_t *_m = flrt.fl_as_multi(" .. tail_v .. ");")
        emit_line(blk, "    i32 _mi; for (_mi = 0; _m && _mi < _m->count; _mi++) " .. t_arr .. "[" .. tostring(n - 1) .. " + _mi] = _m->items[_mi];")
        emit_line(blk, "} else {")
        emit_line(blk, "    " .. t_arr .. "[" .. tostring(n - 1) .. "] = " .. tail_v .. ";")
        emit_line(blk, "}")
        return t_arr, t_cnt
    end

    local function emit_dyn_builtin(blk, fn_node, bname, args)
        if bname == "tostring" then
            return "flrt.fl_std_tostring(" .. DA.expr(blk, fn_node, args[1], false) .. ")"
        elseif bname == "tonumber" then
            local a1 = DA.expr(blk, fn_node, args[1], false)
            local base_s = "0LL"
            if #args >= 2 then
                base_s = "flrt.fl_unbox_int(" .. DA.expr(blk, fn_node, args[2], false) .. ")"
            end
            return "flrt.fl_std_tonumber(" .. a1 .. ", " .. base_s .. ")"
        elseif bname == "type" then
            return "flrt.fl_std_type(" .. DA.expr(blk, fn_node, args[1], false) .. ")"
        elseif bname == "error" then
            local a1 = DA.expr(blk, fn_node, args[1], false)
            emit_line(blk, "flrt.fl_std_error(" .. a1 .. ");")
            return "flrt.fl_nil()"
        elseif bname == "assert" then
            local c = DA.expr(blk, fn_node, args[1], false)
            local m = (#args >= 2) and DA.expr(blk, fn_node, args[2], false) or "flrt.fl_nil()"
            local hm = (#args >= 2) and "1" or "0"
            local t = new_tmp()
            emit_line(blk, "fl_cvar_t " .. t .. " = flrt.fl_std_assert(" .. c .. ", " .. m .. ", " .. hm .. ");")
            return t
        elseif bname == "pcall" then
            local fn_v = DA.expr(blk, fn_node, args[1], false)
            local sub_args = {}
            for i = 2, #args do sub_args[i - 1] = args[i] end
            local ap, ac = emit_arg_array(blk, fn_node, sub_args)
            local t = new_tmp()
            emit_line(blk, "fl_cvar_t " .. t .. " = flrt.fl_pcall(" .. fn_v .. ", " .. ap .. ", " .. ac .. ");")
            return t
        elseif bname == "print" then
            local ap, ac = emit_arg_array(blk, fn_node, args)
            emit_line(blk, "flrt_os.flos_print(" .. ap .. ", " .. ac .. ");")
            return "flrt.fl_nil()"
        elseif bname == "string.len" then
            return "flrt.fl_std_str_len(" .. DA.expr(blk, fn_node, args[1], false) .. ")"
        elseif bname == "string.sub" then
            local s = DA.expr(blk, fn_node, args[1], false)
            local i = DA.expr(blk, fn_node, args[2], false)
            local j = (#args >= 3) and DA.expr(blk, fn_node, args[3], false) or "flrt.fl_nil()"
            local t = new_tmp()
            emit_line(blk, "fl_cvar_t " .. t .. " = flrt.fl_std_str_sub(" .. s .. ", " .. i .. ", " .. j .. ", " .. (#args >= 3 and "1" or "0") .. ");")
            return t
        elseif bname == "string.byte" then
            local s = DA.expr(blk, fn_node, args[1], false)
            local i = (#args >= 2) and DA.expr(blk, fn_node, args[2], false) or "flrt.fl_nil()"
            local t = new_tmp()
            emit_line(blk, "fl_cvar_t " .. t .. " = flrt.fl_std_str_byte(" .. s .. ", " .. i .. ", " .. (#args >= 2 and "1" or "0") .. ");")
            return t
        elseif bname == "string.char" then
            local ap, ac = emit_arg_array(blk, fn_node, args)
            local t = new_tmp()
            emit_line(blk, "fl_cvar_t " .. t .. " = flrt.fl_std_str_char(" .. ap .. ", " .. ac .. ");")
            return t
        elseif bname == "string.find" then
            local s = DA.expr(blk, fn_node, args[1], false)
            local p = DA.expr(blk, fn_node, args[2], false)
            local ini = (#args >= 3) and DA.expr(blk, fn_node, args[3], false) or "flrt.fl_nil()"
            if #args >= 4 then
                local _ = DA.expr(blk, fn_node, args[4], false)
            end
            local t = new_tmp()
            emit_line(blk, "fl_cvar_t " .. t .. " = flrt.fl_std_str_find(" .. s .. ", " .. p .. ", " .. ini .. ", " .. (#args >= 3 and "1" or "0") .. ");")
            return t
        elseif bname == "string.rep" then
            local s = DA.expr(blk, fn_node, args[1], false)
            local n = DA.expr(blk, fn_node, args[2], false)
            local sp = (#args >= 3) and DA.expr(blk, fn_node, args[3], false) or "flrt.fl_nil()"
            local t = new_tmp()
            emit_line(blk, "fl_cvar_t " .. t .. " = flrt.fl_std_str_rep(" .. s .. ", " .. n .. ", " .. sp .. ", " .. (#args >= 3 and "1" or "0") .. ");")
            return t
        elseif bname == "table.insert" then
            local tv = DA.expr(blk, fn_node, args[1], false)
            if #args == 2 then
                local v = DA.expr(blk, fn_node, args[2], false)
                emit_line(blk, "flrt.fl_tbl_insert2(flrt.fl_unbox_table(" .. tv .. "), " .. v .. ");")
            else
                local p = DA.expr(blk, fn_node, args[2], false)
                local v = DA.expr(blk, fn_node, args[3], false)
                emit_line(blk, "flrt.fl_tbl_insert3(flrt.fl_unbox_table(" .. tv .. "), flrt.fl_unbox_int(" .. p .. "), " .. v .. ");")
            end
            return "flrt.fl_nil()"
        elseif bname == "table.remove" then
            local tv = DA.expr(blk, fn_node, args[1], false)
            local pos_s = (#args >= 2) and ("flrt.fl_unbox_int(" .. DA.expr(blk, fn_node, args[2], false) .. ")") or "0LL"
            local t = new_tmp()
            emit_line(blk, "fl_cvar_t " .. t .. " = flrt.fl_tbl_remove(flrt.fl_unbox_table(" .. tv .. "), " .. pos_s .. ", " .. (#args >= 2 and "1" or "0") .. ");")
            return t
        elseif bname == "table.concat" then
            local tv = DA.expr(blk, fn_node, args[1], false)
            local sp = (#args >= 2) and DA.expr(blk, fn_node, args[2], false) or "flrt.fl_nil()"
            local si = (#args >= 3) and DA.expr(blk, fn_node, args[3], false) or "flrt.fl_nil()"
            local ej = (#args >= 4) and DA.expr(blk, fn_node, args[4], false) or "flrt.fl_nil()"
            local t = new_tmp()
            emit_line(blk, "fl_cvar_t " .. t .. " = flrt.fl_std_tbl_concat(" .. tv .. ", " .. sp .. ", " .. si .. ", " .. ej .. ", " .. tostring(#args) .. ");")
            return t
        elseif bname == "io.write" then
            local s = DA.expr(blk, fn_node, args[1], false)
            return "flrt_os.flos_io_write(" .. s .. ")"
        elseif bname == "io.ewrite" then
            local s = DA.expr(blk, fn_node, args[1], false)
            return "flrt_os.flos_io_ewrite(" .. s .. ")"
        elseif bname == "io.read_file" then
            local p = DA.expr(blk, fn_node, args[1], false)
            local t = new_tmp()
            emit_line(blk, "fl_cvar_t " .. t .. " = flrt_os.flos_read_file(" .. p .. ");")
            return t
        elseif bname == "io.write_file" then
            local p = DA.expr(blk, fn_node, args[1], false)
            local c = DA.expr(blk, fn_node, args[2], false)
            local t = new_tmp()
            emit_line(blk, "fl_cvar_t " .. t .. " = flrt_os.flos_write_file(" .. p .. ", " .. c .. ");")
            return t
        elseif bname == "os.args" then
            local t = new_tmp()
            emit_line(blk, "fl_cvar_t " .. t .. " = flrt_os.flos_args();")
            return t
        elseif bname == "os.exit" then
            local c = DA.expr(blk, fn_node, args[1], false)
            emit_line(blk, "flrt_os.flos_exit(" .. c .. ");")
            return "flrt.fl_nil()"
        elseif bname == "flrt.mark" then
            return "flrt.fl_box_int((i64)flrt.fl_mark())"
        elseif bname == "flrt.release" then
            local m = DA.expr(blk, fn_node, args[1], false)
            emit_line(blk, "flrt.fl_release((u64)flrt.fl_unbox_int(" .. m .. "));")
            return "flrt.fl_nil()"
        elseif bname == "flrt.reset" then
            emit_line(blk, "flrt.fl_reset();")
            return "flrt.fl_nil()"
        elseif bname == "flrt.arena_used" then
            return "flrt.fl_box_int((i64)flrt.fl_arena_used())"
        end

        -- Delegate `mem.*`, `bit.*`, `hal.*`, `sys.*` intrinsics via unboxed bridge!
        local unboxed_args = {}
        for i = 1, #args do
            if args[i].tag == "Str" and (bname == "hal.sym" or bname == "mem.cstr") then
                unboxed_args[i] = args[i]
            else
                local cv = DA.expr(blk, fn_node, args[i], false)
                local ut = new_tmp()
                emit_line(blk, "i64 " .. ut .. " = flrt.fl_unbox_int(" .. cv .. ");")
                unboxed_args[i] = { tag = "Var", resolved_var = { kind = "local", cname = ut } }
            end
        end
        local res_i64 = emit_sys_builtin(blk, bname, unboxed_args)
        return "flrt.fl_box_int(" .. res_i64 .. ")"
    end

    local function emit_closure_alloc(blk, cur_fn_node, target_fn)
        local nup = #target_fn.upvals
        local cl_t = new_tmp()
        emit_line(blk, "fl_closure_t *" .. cl_t .. " = flrt.fl_closure_new((void *)&" .. target_fn.csym .. ", " .. tostring(nup) .. ", " .. tostring(#target_fn.params) .. ", " .. (target_fn.is_vararg and "1" or "0") .. ");")
        for ui = 1, nup do
            local uvid = target_fn.upvals[ui]
            local uv = G.sctx.vars[uvid]
            local cell_expr = nil
            if cur_fn_node and cur_fn_node.upval_map and cur_fn_node.upval_map[uvid] then
                cell_expr = "_upv[" .. tostring(cur_fn_node.upval_map[uvid] - 1) .. "]"
            else
                cell_expr = uv.cname
            end
            emit_line(blk, cl_t .. "->upvals[" .. tostring(ui - 1) .. "] = " .. cell_expr .. ";")
        end
        return "flrt.fl_box_closure(" .. cl_t .. ")"
    end

    local function emit_lua_fn_call(blk, fn_node, csym, fixed_arity, is_vararg, args, keep_multi)
        local t = new_tmp()
        if not is_vararg then
            local c_args = {}
            for i = 1, fixed_arity do
                c_args[i] = DA.expr(blk, fn_node, args[i], false)
            end
            local raw_call = csym .. "(" .. table.concat(c_args, ", ") .. ")"
            if not keep_multi then
                raw_call = "flrt.fl_first(" .. raw_call .. ")"
            end
            emit_line(blk, "fl_cvar_t " .. t .. " = " .. raw_call .. ";")
            return t
        end

        -- Vararg Lua function: fixed params followed by `fl_cvar_t varargs` (FL_MULTI)
        local c_args = {}
        for i = 1, fixed_arity do
            c_args[i] = DA.expr(blk, fn_node, args[i], false)
        end
        local va_args = {}
        for i = fixed_arity + 1, #args do
            va_args[i - fixed_arity] = args[i]
        end
        local ap, ac = emit_arg_array(blk, fn_node, va_args)
        local tm = new_tmp()
        emit_line(blk, "fl_multi_t *" .. tm .. " = flrt.fl_multi_new(" .. ac .. ");")
        emit_line(blk, "{ i32 _vi; for (_vi = 0; _vi < " .. ac .. "; _vi++) " .. tm .. "->items[_vi] = (" .. ap .. ")[_vi]; }")
        c_args[fixed_arity + 1] = "flrt.fl_box_multi(" .. tm .. ")"
        local raw_call = csym .. "(" .. table.concat(c_args, ", ") .. ")"
        if not keep_multi then
            raw_call = "flrt.fl_first(" .. raw_call .. ")"
        end
        emit_line(blk, "fl_cvar_t " .. t .. " = " .. raw_call .. ";")
        return t
    end

    DA.expr = function(blk, fn_node, e, keep_multi)
        local tag = e.tag
        if tag == "Nil" then
            return "flrt.fl_nil()"
        elseif tag == "Bool" then
            return "flrt.fl_box_bool(" .. (e.val and "1" or "0") .. ")"
        elseif tag == "Int" then
            return "flrt.fl_box_int(" .. format_i64_lit(e.ival) .. ")"
        elseif tag == "Str" then
            return ro_str_cvar_expr(e.val)
        elseif tag == "Vararg" then
            if keep_multi then
                return fn_node.vararg_cname
            end
            return "flrt.fl_first(" .. fn_node.vararg_cname .. ")"
        elseif tag == "Paren" then
            -- In Lua, `(f())` forces multi-return truncation to 1 value!
            return DA.expr(blk, fn_node, e.expr, false)
        elseif tag == "Var" then
            return var_read_cvar(fn_node, e.resolved_var)
        elseif tag == "Field" then
            local base_v = DA.expr(blk, fn_node, e.base, false)
            local t = new_tmp()
            emit_line(blk, "fl_cvar_t " .. t .. " = flrt.fl_tbl_get_str(flrt.fl_unbox_table(" .. base_v .. "), " .. ro_str_ptr_expr(e.field) .. ");")
            return t
        elseif tag == "Index" then
            local base_v = DA.expr(blk, fn_node, e.base, false)
            local idx_v = DA.expr(blk, fn_node, e.idx, false)
            local t = new_tmp()
            emit_line(blk, "fl_cvar_t " .. t .. " = flrt.fl_tbl_get(flrt.fl_unbox_table(" .. base_v .. "), " .. idx_v .. ");")
            return t
        elseif tag == "Table" then
            local n_list = 0
            local n_hash = 0
            for i = 1, #e.fields do
                if e.fields[i].kind == "list_val" then n_list = n_list + 1 else n_hash = n_hash + 1 end
            end
            local tt = new_tmp()
            emit_line(blk, "fl_table_t *" .. tt .. " = flrt.fl_tbl_new(" .. tostring(n_list) .. ", " .. tostring(n_hash) .. ");")
            local seq_i = 0
            for i = 1, #e.fields do
                local f = e.fields[i]
                if f.kind == "name_key" then
                    local ve = DA.expr(blk, fn_node, f.val, false)
                    emit_line(blk, "flrt.fl_tbl_set_str(" .. tt .. ", " .. ro_str_ptr_expr(f.key) .. ", " .. ve .. ");")
                elseif f.kind == "expr_key" then
                    local ke = DA.expr(blk, fn_node, f.key, false)
                    local ve = DA.expr(blk, fn_node, f.val, false)
                    emit_line(blk, "flrt.fl_tbl_set(" .. tt .. ", " .. ke .. ", " .. ve .. ");")
                else
                    seq_i = seq_i + 1
                    local is_last = (i == #e.fields)
                    local may_multi = is_last and (f.val.tag == "Vararg" or f.val.tag == "Call" or f.val.tag == "MethodCall")
                    if may_multi then
                        local ve = DA.expr(blk, fn_node, f.val, true)
                        emit_line(blk, "if (flrt.fl_is_multi(" .. ve .. ")) {")
                        emit_line(blk, "    const fl_multi_t *_m = flrt.fl_as_multi(" .. ve .. ");")
                        emit_line(blk, "    i32 _mi; for (_mi = 0; _m && _mi < _m->count; _mi++) flrt.fl_tbl_set_int(" .. tt .. ", " .. tostring(seq_i) .. "LL + _mi, _m->items[_mi]);")
                        emit_line(blk, "} else {")
                        emit_line(blk, "    flrt.fl_tbl_set_int(" .. tt .. ", " .. tostring(seq_i) .. "LL, " .. ve .. ");")
                        emit_line(blk, "}")
                    else
                        local ve = DA.expr(blk, fn_node, f.val, false)
                        emit_line(blk, "flrt.fl_tbl_set_int(" .. tt .. ", " .. tostring(seq_i) .. "LL, " .. ve .. ");")
                    end
                end
            end
            return "flrt.fl_box_table(" .. tt .. ")"
        elseif tag == "FuncDef" then
            return emit_closure_alloc(blk, fn_node, e)
        elseif tag == "UnOp" then
            local x = DA.expr(blk, fn_node, e.expr, false)
            if e.op == "not" then return "flrt.fl_box_bool(flrt.fl_truthy(" .. x .. ") ? 0 : 1)"
            elseif e.op == "-" then return "flrt.fl_dyn_unm(" .. x .. ")"
            elseif e.op == "~" then return "flrt.fl_dyn_bnot(" .. x .. ")"
            elseif e.op == "#" then return "flrt.fl_dyn_len(" .. x .. ")"
            end
        elseif tag == "BinOp" then
            local op = e.op
            if op == "and" then
                local ta = new_tmp()
                local tr = new_tmp()
                emit_line(blk, "fl_cvar_t " .. ta .. " = " .. DA.expr(blk, fn_node, e.lhs, false) .. ";")
                emit_line(blk, "fl_cvar_t " .. tr .. ";")
                emit_line(blk, "if (flrt.fl_truthy(" .. ta .. ")) {")
                local rb = DA.expr(blk, fn_node, e.rhs, false)
                emit_line(blk, "    " .. tr .. " = " .. rb .. ";")
                emit_line(blk, "} else {")
                emit_line(blk, "    " .. tr .. " = " .. ta .. ";")
                emit_line(blk, "}")
                return tr
            elseif op == "or" then
                local ta = new_tmp()
                local tr = new_tmp()
                emit_line(blk, "fl_cvar_t " .. ta .. " = " .. DA.expr(blk, fn_node, e.lhs, false) .. ";")
                emit_line(blk, "fl_cvar_t " .. tr .. ";")
                emit_line(blk, "if (flrt.fl_truthy(" .. ta .. ")) {")
                emit_line(blk, "    " .. tr .. " = " .. ta .. ";")
                emit_line(blk, "} else {")
                local rb = DA.expr(blk, fn_node, e.rhs, false)
                emit_line(blk, "    " .. tr .. " = " .. rb .. ";")
                emit_line(blk, "}")
                return tr
            end
            local l = DA.expr(blk, fn_node, e.lhs, false)
            local r = DA.expr(blk, fn_node, e.rhs, false)
            local t = new_tmp()
            local c_op = nil
            if op == "+" then c_op = "flrt.fl_dyn_add(" .. l .. ", " .. r .. ")"
            elseif op == "-" then c_op = "flrt.fl_dyn_sub(" .. l .. ", " .. r .. ")"
            elseif op == "*" then c_op = "flrt.fl_dyn_mul(" .. l .. ", " .. r .. ")"
            elseif op == "//" or op == "/" then c_op = "flrt.fl_dyn_idiv(" .. l .. ", " .. r .. ")"
            elseif op == "%" then c_op = "flrt.fl_dyn_mod(" .. l .. ", " .. r .. ")"
            elseif op == "&" then c_op = "flrt.fl_dyn_band(" .. l .. ", " .. r .. ")"
            elseif op == "|" then c_op = "flrt.fl_dyn_bor(" .. l .. ", " .. r .. ")"
            elseif op == "~" then c_op = "flrt.fl_dyn_bxor(" .. l .. ", " .. r .. ")"
            elseif op == "<<" then c_op = "flrt.fl_dyn_shl(" .. l .. ", " .. r .. ")"
            elseif op == ">>" then c_op = "flrt.fl_dyn_shr(" .. l .. ", " .. r .. ")"
            elseif op == ".." then c_op = "flrt.fl_dyn_concat(" .. l .. ", " .. r .. ")"
            elseif op == "==" then c_op = "flrt.fl_box_bool(flrt.fl_cvar_eq(" .. l .. ", " .. r .. "))"
            elseif op == "~=" then c_op = "flrt.fl_box_bool(flrt.fl_cvar_eq(" .. l .. ", " .. r .. ") ? 0 : 1)"
            elseif op == "<"  then c_op = "flrt.fl_box_bool(flrt.fl_dyn_lt(" .. l .. ", " .. r .. "))"
            elseif op == "<=" then c_op = "flrt.fl_box_bool(flrt.fl_dyn_le(" .. l .. ", " .. r .. "))"
            elseif op == ">"  then c_op = "flrt.fl_box_bool(flrt.fl_dyn_lt(" .. r .. ", " .. l .. "))"
            elseif op == ">=" then c_op = "flrt.fl_box_bool(flrt.fl_dyn_le(" .. r .. ", " .. l .. "))"
            else error("unsupported binary op '" .. op .. "'")
            end
            emit_line(blk, "fl_cvar_t " .. t .. " = " .. c_op .. ";")
            return t
        elseif tag == "Call" then
            local res = nil
            if e.call_kind == "global_builtin" or e.call_kind == "pkg_builtin" then
                if e.builtin_name == "hal.fn_ptr" then
                    res = "flrt.fl_box_int((i64)(u64)&" .. e.fn_ptr_sym .. ")"
                else
                    res = emit_dyn_builtin(blk, fn_node, e.builtin_name, e.args)
                end
            elseif e.call_kind == "extern_fn" then
                local s = e.extern_sig
                res = emit_dyn_call_to_sys(blk, fn_node, s.cname, s.ptypes, s.ret_t, e.args)
            elseif e.call_kind == "direct_fn" then
                local tv = e.target_var
                if tv.tier == "sys" then
                    res = emit_dyn_call_to_sys(blk, fn_node, tv.csym, tv.sys_sig.ptypes, tv.sys_sig.ret_t, e.args)
                else
                    return emit_lua_fn_call(blk, fn_node, tv.csym, tv.arity, tv.is_vararg, e.args, keep_multi)
                end
            elseif e.call_kind == "ext_pkg_fn" then
                local sig = e.ext_sig
                if sig.tier == "sys" then
                    res = emit_dyn_call_to_sys(blk, fn_node, sig.csym, sig.ptypes, sig.ret_t, e.args)
                else
                    return emit_lua_fn_call(blk, fn_node, sig.csym, sig.arity, sig.is_vararg, e.args, keep_multi)
                end
            else
                local cal_v = DA.expr(blk, fn_node, e.callee, false)
                local ap, ac = emit_arg_array(blk, fn_node, e.args)
                local t = new_tmp()
                local raw_c = "flrt.fl_call_closure(" .. cal_v .. ", " .. ap .. ", " .. ac .. ")"
                if not keep_multi then
                    raw_c = "flrt.fl_first(" .. raw_c .. ")"
                end
                emit_line(blk, "fl_cvar_t " .. t .. " = " .. raw_c .. ";")
                return t
            end
            if not keep_multi then
                return "flrt.fl_first(" .. res .. ")"
            end
            return res
        elseif tag == "MethodCall" then
            local rv = DA.expr(blk, fn_node, e.recv, false)
            local ap, ac = emit_arg_array(blk, fn_node, e.args)
            local t = new_tmp()
            local raw_c = "flrt.fl_call_method(" .. rv .. ", " .. ro_str_ptr_expr(e.method) .. ", " .. ap .. ", " .. ac .. ")"
            if not keep_multi then
                raw_c = "flrt.fl_first(" .. raw_c .. ")"
            end
            emit_line(blk, "fl_cvar_t " .. t .. " = " .. raw_c .. ";")
            return t
        end
        error("unhandled dynamic expression tag '" .. tostring(tag) .. "'")
    end

    -- Evaluate RHS list for `n_targets` variables (preserving Lua multi-return on trailing expression!).
    local function eval_explist_for_targets(blk, fn_node, rhs, n_targets)
        local vals = {}
        local nr = #rhs
        if nr == 0 then
            for i = 1, n_targets do vals[i] = "flrt.fl_nil()" end
            return vals
        end
        for i = 1, nr - 1 do
            local v = DA.expr(blk, fn_node, rhs[i], false)
            if i <= n_targets then
                vals[i] = v
            end
        end
        if nr > n_targets then
            local _ = DA.expr(blk, fn_node, rhs[nr], false)
            return vals
        end
        if nr == n_targets then
            vals[nr] = DA.expr(blk, fn_node, rhs[nr], false)
            return vals
        end
        -- `nr < n_targets`: trailing expression may expand to multiple values!
        local last_v = DA.expr(blk, fn_node, rhs[nr], true)
        for k = nr, n_targets do
            local tk = new_tmp()
            emit_line(blk, "fl_cvar_t " .. tk .. " = flrt.fl_nth(" .. last_v .. ", " .. tostring(k - nr) .. ");")
            vals[k] = tk
        end
        return vals
    end

    local function declare_local_cvar(blk, vi, init_expr)
        if vi.captured then
            emit_line(blk, "fl_cvar_t *" .. vi.cname .. " = flrt.fl_box_cell(flrt.fl_first(" .. init_expr .. "));")
        else
            emit_line(blk, "fl_cvar_t " .. vi.cname .. " = flrt.fl_first(" .. init_expr .. ");")
        end
    end

    DA.block = function(blk, fn_node, stmts, cont_lbl, brk_lbl)
        for i = 1, #stmts do
            local s = stmts[i]
            local st = s.tag
            if st == "LocalVars" then
                local rvals = eval_explist_for_targets(blk, fn_node, s.rhs, #s.var_infos)
                for ni = 1, #s.var_infos do
                    declare_local_cvar(blk, s.var_infos[ni], rvals[ni])
                end
            elseif st == "LocalFunc" then
                declare_local_cvar(blk, s.var_info, "flrt.fl_nil()")
                local cl_e = emit_closure_alloc(blk, fn_node, s.fn)
                emit_var_write_cvar(blk, fn_node, s.var_info, cl_e)
            elseif st == "Assign" then
                -- Pre-evaluate LHS base/key expressions + RHS values to preserve exact Lua parallel assignment!
                local l_prep = {}
                for li = 1, #s.lhs do
                    local lv = s.lhs[li]
                    if lv.tag == "Field" then
                        l_prep[li] = { base = DA.expr(blk, fn_node, lv.base, false) }
                    elseif lv.tag == "Index" then
                        l_prep[li] = {
                            base = DA.expr(blk, fn_node, lv.base, false),
                            idx  = DA.expr(blk, fn_node, lv.idx, false),
                        }
                    end
                end
                local rvals = eval_explist_for_targets(blk, fn_node, s.rhs, #s.lhs)
                for li = 1, #s.lhs do
                    local lv = s.lhs[li]
                    local rv = rvals[li]
                    if lv.tag == "Var" then
                        emit_var_write_cvar(blk, fn_node, lv.resolved_var, rv)
                    elseif lv.tag == "Field" then
                        emit_line(blk, "flrt.fl_tbl_set_str(flrt.fl_unbox_table(" .. l_prep[li].base .. "), " .. ro_str_ptr_expr(lv.field) .. ", " .. rv .. ");")
                    elseif lv.tag == "Index" then
                        emit_line(blk, "flrt.fl_tbl_set(flrt.fl_unbox_table(" .. l_prep[li].base .. "), " .. l_prep[li].idx .. ", " .. rv .. ");")
                    end
                end
            elseif st == "CallStmt" then
                local ce = DA.expr(blk, fn_node, s.call, false)
                emit_line(blk, "(void)(" .. ce .. ");")
            elseif st == "If" then
                local end_if = new_lbl("endif")
                for bi = 1, #s.branches do
                    local br = s.branches[bi]
                    local ce = DA.expr(blk, fn_node, br.cond, false)
                    emit_line(blk, "if (flrt.fl_truthy(" .. ce .. ")) {")
                    DA.block(blk, fn_node, br.body, cont_lbl, brk_lbl)
                    emit_line(blk, "goto " .. end_if .. ";")
                    emit_line(blk, "}")
                end
                if s.else_body then
                    emit_line(blk, "{")
                    DA.block(blk, fn_node, s.else_body, cont_lbl, brk_lbl)
                    emit_line(blk, "}")
                end
                emit_line(blk, end_if .. ": ;")
            elseif st == "While" then
                local l_top = new_lbl("wtop")
                local l_end = new_lbl("wend")
                emit_line(blk, l_top .. ": ;")
                local ce = DA.expr(blk, fn_node, s.cond, false)
                emit_line(blk, "if (!flrt.fl_truthy(" .. ce .. ")) goto " .. l_end .. ";")
                emit_line(blk, "{")
                DA.block(blk, fn_node, s.body, l_top, l_end)
                emit_line(blk, "}")
                emit_line(blk, "goto " .. l_top .. ";")
                emit_line(blk, l_end .. ": ;")
            elseif st == "Repeat" then
                local l_top = new_lbl("rtop")
                local l_cont = new_lbl("rcont")
                local l_end = new_lbl("rend")
                emit_line(blk, "{")
                emit_line(blk, l_top .. ": ;")
                DA.block(blk, fn_node, s.body, l_cont, l_end)
                emit_line(blk, l_cont .. ": ;")
                local ce = DA.expr(blk, fn_node, s.cond, false)
                emit_line(blk, "if (!flrt.fl_truthy(" .. ce .. ")) goto " .. l_top .. ";")
                emit_line(blk, "}")
                emit_line(blk, l_end .. ": ;")
            elseif st == "ForNum" then
                local l_top = new_lbl("ftop")
                local l_step = new_lbl("fstep")
                local l_end = new_lbl("fend")
                local v_init = DA.expr(blk, fn_node, s.start_e, false)
                local v_stop = DA.expr(blk, fn_node, s.stop_e, false)
                local v_step = s.step_e and ("flrt.fl_unbox_int(" .. DA.expr(blk, fn_node, s.step_e, false) .. ")") or "1LL"
                local t_cur = new_tmp()
                local t_lim = new_tmp()
                local t_stp = new_tmp()
                emit_line(blk, "{")
                emit_line(blk, "i64 " .. t_cur .. " = flrt.fl_unbox_int(" .. v_init .. ");")
                emit_line(blk, "i64 " .. t_lim .. " = flrt.fl_unbox_int(" .. v_stop .. ");")
                emit_line(blk, "i64 " .. t_stp .. " = " .. v_step .. ";")
                emit_line(blk, l_top .. ": ;")
                emit_line(blk, "if ((" .. t_stp .. " > 0 && " .. t_cur .. " > " .. t_lim .. ") || (" .. t_stp .. " <= 0 && " .. t_cur .. " < " .. t_lim .. ")) goto " .. l_end .. ";")
                emit_line(blk, "{")
                declare_local_cvar(blk, s.var_info, "flrt.fl_box_int(" .. t_cur .. ")")
                DA.block(blk, fn_node, s.body, l_step, l_end)
                emit_line(blk, "}")
                emit_line(blk, l_step .. ": ;")
                emit_line(blk, t_cur .. " = (i64)((u64)" .. t_cur .. " + (u64)" .. t_stp .. ");")
                emit_line(blk, "goto " .. l_top .. ";")
                emit_line(blk, l_end .. ": ;")
                emit_line(blk, "}")
            elseif st == "ForIn" then
                local l_top = new_lbl("fitop")
                local l_step = new_lbl("fistep")
                local l_end = new_lbl("fiend")
                if s.iter_kind == "pairs" then
                    local tv = DA.expr(blk, fn_node, s.iter_tbl, false)
                    local t_tbl = new_tmp()
                    local t_k = new_tmp()
                    local t_v = new_tmp()
                    emit_line(blk, "{")
                    emit_line(blk, "fl_table_t *" .. t_tbl .. " = flrt.fl_unbox_table(" .. tv .. ");")
                    emit_line(blk, "fl_cvar_t " .. t_k .. " = flrt.fl_nil();")
                    emit_line(blk, "fl_cvar_t " .. t_v .. " = flrt.fl_nil();")
                    emit_line(blk, l_top .. ": ;")
                    emit_line(blk, t_k .. " = flrt.fl_tbl_next(" .. t_tbl .. ", " .. t_k .. ", &" .. t_v .. ");")
                    emit_line(blk, "if (" .. t_k .. " == 0ULL) goto " .. l_end .. ";")
                    emit_line(blk, "{")
                    if s.var_infos[1] then declare_local_cvar(blk, s.var_infos[1], t_k) end
                    if s.var_infos[2] then declare_local_cvar(blk, s.var_infos[2], t_v) end
                    for vi_k = 3, #s.var_infos do
                        declare_local_cvar(blk, s.var_infos[vi_k], "flrt.fl_nil()")
                    end
                    DA.block(blk, fn_node, s.body, l_step, l_end)
                    emit_line(blk, "}")
                    emit_line(blk, l_step .. ": ;")
                    emit_line(blk, "goto " .. l_top .. ";")
                    emit_line(blk, l_end .. ": ;")
                    emit_line(blk, "}")
                elseif s.iter_kind == "ipairs" then
                    local tv = DA.expr(blk, fn_node, s.iter_tbl, false)
                    local t_tbl = new_tmp()
                    local t_idx = new_tmp()
                    local t_v = new_tmp()
                    emit_line(blk, "{")
                    emit_line(blk, "fl_table_t *" .. t_tbl .. " = flrt.fl_unbox_table(" .. tv .. ");")
                    emit_line(blk, "i64 " .. t_idx .. " = 0;")
                    emit_line(blk, l_top .. ": ;")
                    emit_line(blk, t_idx .. "++;")
                    emit_line(blk, "fl_cvar_t " .. t_v .. " = flrt.fl_tbl_get_int(" .. t_tbl .. ", " .. t_idx .. ");")
                    emit_line(blk, "if (" .. t_v .. " == 0ULL) goto " .. l_end .. ";")
                    emit_line(blk, "{")
                    if s.var_infos[1] then declare_local_cvar(blk, s.var_infos[1], "flrt.fl_box_int(" .. t_idx .. ")") end
                    if s.var_infos[2] then declare_local_cvar(blk, s.var_infos[2], t_v) end
                    for vi_k = 3, #s.var_infos do
                        declare_local_cvar(blk, s.var_infos[vi_k], "flrt.fl_nil()")
                    end
                    DA.block(blk, fn_node, s.body, l_step, l_end)
                    emit_line(blk, "}")
                    emit_line(blk, l_step .. ": ;")
                    emit_line(blk, "goto " .. l_top .. ";")
                    emit_line(blk, l_end .. ": ;")
                    emit_line(blk, "}")
                else
                    -- Generic Lua iterator protocol: `local _f, _s, _var = explist`
                    local it_vals = eval_explist_for_targets(blk, fn_node, s.iters, 3)
                    local t_f = new_tmp(); local t_s = new_tmp(); local t_c = new_tmp()
                    local t_a = new_tmp(); local t_r = new_tmp()
                    emit_line(blk, "{")
                    emit_line(blk, "fl_cvar_t " .. t_f .. " = " .. it_vals[1] .. ";")
                    emit_line(blk, "fl_cvar_t " .. t_s .. " = " .. it_vals[2] .. ";")
                    emit_line(blk, "fl_cvar_t " .. t_c .. " = " .. it_vals[3] .. ";")
                    emit_line(blk, l_top .. ": ;")
                    emit_line(blk, "fl_cvar_t " .. t_a .. "[2]; " .. t_a .. "[0] = " .. t_s .. "; " .. t_a .. "[1] = " .. t_c .. ";")
                    emit_line(blk, "fl_cvar_t " .. t_r .. " = flrt.fl_call_closure(" .. t_f .. ", &" .. t_a .. "[0], 2);")
                    emit_line(blk, t_c .. " = flrt.fl_first(" .. t_r .. ");")
                    emit_line(blk, "if (" .. t_c .. " == 0ULL) goto " .. l_end .. ";")
                    emit_line(blk, "{")
                    for vi_k = 1, #s.var_infos do
                        declare_local_cvar(blk, s.var_infos[vi_k], "flrt.fl_nth(" .. t_r .. ", " .. tostring(vi_k - 1) .. ")")
                    end
                    DA.block(blk, fn_node, s.body, l_step, l_end)
                    emit_line(blk, "}")
                    emit_line(blk, l_step .. ": ;")
                    emit_line(blk, "goto " .. l_top .. ";")
                    emit_line(blk, l_end .. ": ;")
                    emit_line(blk, "}")
                end
            elseif st == "Do" then
                emit_line(blk, "{")
                DA.block(blk, fn_node, s.body, cont_lbl, brk_lbl)
                emit_line(blk, "}")
            elseif st == "Break" then
                emit_line(blk, "goto " .. brk_lbl .. ";")
            elseif st == "Continue" then
                emit_line(blk, "goto " .. cont_lbl .. ";")
            elseif st == "Label" then
                emit_line(blk, "fllbl_" .. s.name .. ": ;")
            elseif st == "Goto" then
                emit_line(blk, "goto fllbl_" .. s.name .. ";")
            elseif st == "Return" then
                local nv = #s.vals
                if nv == 0 then
                    emit_line(blk, "return flrt.fl_nil();")
                elseif nv == 1 then
                    local rv = DA.expr(blk, fn_node, s.vals[1], true)
                    emit_line(blk, "return " .. rv .. ";")
                else
                    -- Multi-return >= 2 values (trailing element may itself be multi!)
                    local fixed = {}
                    for ri = 1, nv - 1 do
                        fixed[ri] = DA.expr(blk, fn_node, s.vals[ri], false)
                    end
                    local last_e = s.vals[nv]
                    local may_m = (last_e.tag == "Vararg" or last_e.tag == "Call" or last_e.tag == "MethodCall")
                    if not may_m then
                        local lv = DA.expr(blk, fn_node, last_e, false)
                        local tm = new_tmp()
                        emit_line(blk, "fl_multi_t *" .. tm .. " = flrt.fl_multi_new(" .. tostring(nv) .. ");")
                        for ri = 1, nv - 1 do
                            emit_line(blk, tm .. "->items[" .. tostring(ri - 1) .. "] = " .. fixed[ri] .. ";")
                        end
                        emit_line(blk, tm .. "->items[" .. tostring(nv - 1) .. "] = " .. lv .. ";")
                        emit_line(blk, "return flrt.fl_box_multi(" .. tm .. ");")
                    else
                        local lv = DA.expr(blk, fn_node, last_e, true)
                        local tc = new_tmp(); local tm = new_tmp()
                        emit_line(blk, "i32 " .. tc .. " = " .. tostring(nv - 1) .. " + (flrt.fl_is_multi(" .. lv .. ") ? (flrt.fl_as_multi(" .. lv .. ")->count) : 1);")
                        emit_line(blk, "fl_multi_t *" .. tm .. " = flrt.fl_multi_new(" .. tc .. ");")
                        for ri = 1, nv - 1 do
                            emit_line(blk, tm .. "->items[" .. tostring(ri - 1) .. "] = " .. fixed[ri] .. ";")
                        end
                        emit_line(blk, "if (flrt.fl_is_multi(" .. lv .. ")) {")
                        emit_line(blk, "    const fl_multi_t *_m = flrt.fl_as_multi(" .. lv .. ");")
                        emit_line(blk, "    i32 _mi; for (_mi = 0; _m && _mi < _m->count; _mi++) " .. tm .. "->items[" .. tostring(nv - 1) .. " + _mi] = _m->items[_mi];")
                        emit_line(blk, "} else { " .. tm .. "->items[" .. tostring(nv - 1) .. "] = " .. lv .. "; }")
                        emit_line(blk, "return flrt.fl_box_multi(" .. tm .. ");")
                    end
                end
            end
        end
    end

    -- =========================================================================
    -- Assemble Compilation Unit Sections
    -- =========================================================================
    local body_sec = {}
    local init_sec = {}
    local proto_sec = {}

    -- 1. Emit TopVars dynamic initialization into `init_sec`
    emit_line(init_sec, "static i64 _fl_mod_inited = 0;")
    emit_line(init_sec, "void __fl_init_" .. chunk.pkg .. "(void) {")
    emit_line(init_sec, "    if (_fl_mod_inited) return;")
    emit_line(init_sec, "    _fl_mod_inited = 1;")
    for i = 1, #chunk.decls do
        local d = chunk.decls[i]
        if d.tag == "TopVars" and not d.is_bss then
            -- Only emit runtime init when at least one var in this decl is not raw i64
            local need_rt = false
            for ni = 1, #d.var_infos do
                if not d.var_infos[ni].use_raw_i64 then need_rt = true end
            end
            if need_rt then
                emit_line(init_sec, "    {")
                local rvals = eval_explist_for_targets(init_sec, nil, d.rhs, #d.var_infos)
                for ni = 1, #d.var_infos do
                    local vi = d.var_infos[ni]
                    if vi.use_raw_i64 then
                        emit_line(init_sec, "    " .. vi.cname .. " = flrt.fl_unbox_int(" .. rvals[ni] .. ");")
                    else
                        emit_line(init_sec, "    " .. vi.cname .. " = flrt.fl_first(" .. rvals[ni] .. ");")
                    end
                end
                emit_line(init_sec, "    }")
            end
        elseif d.tag == "TopTableFunc" then
            emit_line(init_sec, "    {")
            local cl_e = emit_closure_alloc(init_sec, nil, d.fn)
            emit_line(init_sec, "    flrt.fl_tbl_set_str(flrt.fl_unbox_table(" .. d.tbl_var.cname .. "), " .. ro_str_ptr_expr(d.field) .. ", " .. cl_e .. ");")
            emit_line(init_sec, "    }")
        end
    end
    emit_line(init_sec, "}")

    -- 2. Emit Anonymous / Nested Local Closures first (with forward prototypes so mutual/self calls work)
    for i = 1, sctx.nanon do
        local afn = sctx.anon_fns[i]
        emit_line(proto_sec, "static fl_cvar_t " .. afn.csym .. "(fl_cvar_t *_args, i32 _nargs, fl_cvar_t **_upv);")
    end

    -- 3. Emit TopFunc forward prototypes + implementations
    for i = 1, #chunk.decls do
        local d = chunk.decls[i]
        if d.tag == "TopFunc" then
            local vi = d.var_info
            local fn = d.fn
            if vi.tier == "sys" then
                emit_line(proto_sec, format_sys_proto(d.sys_sig.ret_t, vi.csym, d.sys_sig.ptypes, fn.param_vars, vi.is_vararg, vi.is_local, false, false) .. ";")
                emit_line(body_sec, format_sys_proto(d.sys_sig.ret_t, vi.csym, d.sys_sig.ptypes, fn.param_vars, vi.is_vararg, vi.is_local, false, true) .. " {")
                SB.block(body_sec, fn.body, d.sys_sig.ret_t, nil, nil)
                if d.sys_sig.ret_t ~= "void" then
                    emit_line(body_sec, "return (" .. ast.ctype_to_c(d.sys_sig.ret_t) .. ")0;")
                end
                emit_line(body_sec, "}")
            else
                local p_decls = {}
                local np = #fn.param_vars
                for pi = 1, np do
                    local pv = fn.param_vars[pi]
                    if pv.captured then
                        p_decls[pi] = "fl_cvar_t _in_" .. pv.cname
                    else
                        p_decls[pi] = "fl_cvar_t " .. pv.cname
                    end
                end
                if vi.is_vararg then
                    p_decls[np + 1] = "fl_cvar_t " .. fn.vararg_cname
                end
                local sig_s = (#p_decls == 0) and "void" or table.concat(p_decls, ", ")
                local st_kw = vi.is_local and "static " or ""
                emit_line(proto_sec, st_kw .. "fl_cvar_t " .. vi.csym .. "(" .. sig_s .. ");")
                if vi.needs_tramp then
                    emit_line(proto_sec, "static fl_cvar_t " .. vi.csym .. "_tramp(fl_cvar_t *_args, i32 _nargs, fl_cvar_t **_upv);")
                end

                emit_line(body_sec, st_kw .. "fl_cvar_t " .. vi.csym .. "(" .. sig_s .. ") {")
                for pi = 1, np do
                    local pv = fn.param_vars[pi]
                    if pv.captured then
                        emit_line(body_sec, "fl_cvar_t *" .. pv.cname .. " = flrt.fl_box_cell(_in_" .. pv.cname .. ");")
                    end
                end
                DA.block(body_sec, fn, fn.body, nil, nil)
                emit_line(body_sec, "return flrt.fl_nil();")
                emit_line(body_sec, "}")

                if vi.needs_tramp then
                    emit_line(body_sec, "static fl_cvar_t " .. vi.csym .. "_tramp(fl_cvar_t *_args, i32 _nargs, fl_cvar_t **_upv) {")
                    emit_line(body_sec, "    (void)_upv; (void)_nargs; (void)_args;")
                    local call_a = {}
                    for pi = 1, np do
                        call_a[pi] = "_args[" .. tostring(pi - 1) .. "]"
                    end
                    if vi.is_vararg then
                        emit_line(body_sec, "    fl_multi_t *_vm = flrt.fl_multi_new(_nargs - " .. tostring(np) .. ");")
                        emit_line(body_sec, "    { i32 _k; for (_k = " .. tostring(np) .. "; _k < _nargs; _k++) _vm->items[_k - " .. tostring(np) .. "] = _args[_k]; }")
                        call_a[np + 1] = "flrt.fl_box_multi(_vm)"
                    end
                    emit_line(body_sec, "    return " .. vi.csym .. "(" .. table.concat(call_a, ", ") .. ");")
                    emit_line(body_sec, "}")
                end
            end
        end
    end

    -- 4. Emit Anonymous / Nested Local Closure Bodies
    for i = 1, sctx.nanon do
        local afn = sctx.anon_fns[i]
        emit_line(body_sec, "static fl_cvar_t " .. afn.csym .. "(fl_cvar_t *_args, i32 _nargs, fl_cvar_t **_upv) {")
        emit_line(body_sec, "    (void)_args; (void)_nargs; (void)_upv;")
        local np = #afn.param_vars
        for pi = 1, np do
            local pv = afn.param_vars[pi]
            declare_local_cvar(body_sec, pv, "_args[" .. tostring(pi - 1) .. "]")
        end
        if afn.is_vararg then
            emit_line(body_sec, "    fl_multi_t *_vm = flrt.fl_multi_new(_nargs - " .. tostring(np) .. ");")
            emit_line(body_sec, "    { i32 _k; for (_k = " .. tostring(np) .. "; _k < _nargs; _k++) _vm->items[_k - " .. tostring(np) .. "] = _args[_k]; }")
            emit_line(body_sec, "    fl_cvar_t " .. afn.vararg_cname .. " = flrt.fl_box_multi(_vm);")
        end
        DA.block(body_sec, afn, afn.body, nil, nil)
        emit_line(body_sec, "    return flrt.fl_nil();")
        emit_line(body_sec, "}")
    end

    -- =========================================================================
    -- Assemble Final C Output Header + Globals + Init + Bodies + Optional main()
    -- =========================================================================
    local out = {}
    emit_line(out, "/* GENERATED BY FLC (Fakelua Bare-Metal Compiler) - DO NOT EDIT */")
    emit_line(out, "package " .. c_pkg .. ";")
    emit_line(out, "import flrt;")
    if not is_kernel then
        emit_line(out, "import flrt_os;")
    end
    emit_line(out, "")
    emit_line(out, "typedef unsigned char      u8;")
    emit_line(out, "typedef signed char        i8;")
    emit_line(out, "typedef unsigned short     u16;")
    emit_line(out, "typedef signed short       i16;")
    emit_line(out, "typedef unsigned int       u32;")
    emit_line(out, "typedef signed int         i32;")
    emit_line(out, "typedef unsigned long long u64;")
    emit_line(out, "typedef signed long long   i64;")
    emit_line(out, "typedef flrt.fl_cvar_t     fl_cvar_t;")
    emit_line(out, "typedef flrt.fl_str_t      fl_str_t;")
    emit_line(out, "typedef flrt.fl_table_t    fl_table_t;")
    emit_line(out, "typedef flrt.fl_multi_t    fl_multi_t;")
    emit_line(out, "typedef flrt.fl_closure_t  fl_closure_t;")
    emit_line(out, "")
    emit_line(out, "extern u32 fl_atomic_xchg32(u32 *p, u32 v);")
    emit_line(out, "extern u64 fl_atomic_xchg64(u64 *p, u64 v);")
    emit_line(out, "extern u32 fl_atomic_cmpxchg32(u32 *p, u32 exp, u32 des);")
    emit_line(out, "extern u64 fl_atomic_cmpxchg64(u64 *p, u64 exp, u64 des);")
    emit_line(out, "extern u64 fl_atomic_add64(u64 *p, i64 delta);")
    emit_line(out, "extern void fl_mfence(void);")

    -- Emit pragma externs / globals
    for i = 1, #chunk.pragmas do
        local p = chunk.pragmas[i]
        if p.kind == "extern" then
            emit_line(out, format_sys_proto(p.ret_t, p.cname, p.ptypes, nil, p.is_vararg, false, true, false) .. ";")
        elseif p.kind == "extern_var" then
            local ct = ast.ctype_to_c(p.vtype)
            local sep = (ct == "void *" or ct == "const char *") and "" or " "
            emit_line(out, "extern " .. ct .. sep .. p.cname .. ";")
        elseif p.kind == "export_var" then
            local ct = ast.ctype_to_c(p.vtype)
            local sep = (ct == "void *" or ct == "const char *") and "" or " "
            emit_line(out, ct .. sep .. p.cname .. " = (" .. ct .. ")" .. format_i64_lit(p.init_val) .. ";")
        elseif p.kind == "export_bss" then
            emit_line(out, "u8 " .. p.cname .. "[" .. tostring(p.size) .. "];")
        end
    end

    -- Emit `hal.sym` external symbol declarations (sorted deterministically!)
    local hsyms = {}
    local nhs = 0
    for k, _ in pairs(G.hal_syms) do nhs = nhs + 1; hsyms[nhs] = k end
    for i = 2, nhs do
        local key = hsyms[i]; local j = i - 1
        while j >= 1 and hsyms[j] > key do hsyms[j + 1] = hsyms[j]; j = j - 1 end
        hsyms[j + 1] = key
    end
    for i = 1, nhs do
        emit_line(out, "extern u8 " .. hsyms[i] .. "[];")
    end

    -- Emit external cross-package function prototypes (sorted deterministically!)
    local erefs = {}
    local ner = 0
    for k, _ in pairs(sctx.ext_refs) do ner = ner + 1; erefs[ner] = k end
    for i = 2, ner do
        local key = erefs[i]; local j = i - 1
        while j >= 1 and erefs[j] > key do erefs[j + 1] = erefs[j]; j = j - 1 end
        erefs[j + 1] = key
    end
    for i = 1, ner do
        local sig = sctx.ext_refs[erefs[i]]
        if sig.tier == "sys" then
            emit_line(out, format_sys_proto(sig.ret_t, sig.csym, sig.ptypes, nil, sig.is_vararg, false, true, false) .. ";")
        else
            local ps = {}
            local total_p = sig.arity + (sig.is_vararg and 1 or 0)
            for pi = 1, total_p do ps[pi] = "fl_cvar_t" end
            local ps_s = (total_p == 0) and "void" or table.concat(ps, ", ")
            emit_line(out, "extern fl_cvar_t " .. sig.csym .. "(" .. ps_s .. ");")
        end
    end

    -- Emit static `.rodata` string descriptors (u64 hdr guarantees 8-byte alignment!)
    if G.nstrs > 0 then
        emit_line(out, "")
        for i = 1, G.nstrs do
            local s = G.str_list[i]
            local slen = #s
            local h = fnv1a_32(s)
            local hdr_u64 = (slen & 0xFFFFFFFF) | ((h & 0xFFFFFFFF) << 32)
            local pad_len = ((slen + 1 + 7) // 8) * 8
            local bytes = {}
            for bi = 1, slen do
                bytes[bi] = tostring(string.byte(s, bi))
            end
            for bi = slen + 1, pad_len do
                bytes[bi] = "0"
            end
            emit_line(out, "static const struct { u64 hdr; u8 b[" .. tostring(pad_len) .. "]; } _fls_" .. tostring(i)
                .. " = { (u64)" .. format_i64_lit(hdr_u64) .. ", { " .. table.concat(bytes, ", ") .. " } };")
        end
    end

    -- Emit static `mem.bss` buffers & TopVars globals
    emit_line(out, "")
    for i = 1, sctx.nbss do
        local b = sctx.bss_list[i]
        local words = (b.size + b.align + 7) // 8
        if words < 1 then words = 1 end
        emit_line(out, "static u64 " .. b.csym .. "[" .. tostring(words) .. "];")
    end
    for i = 1, #chunk.decls do
        local d = chunk.decls[i]
        if d.tag == "TopVars" and not d.is_bss then
            for ni = 1, #d.var_infos do
                local vi = d.var_infos[ni]
                if vi.use_raw_i64 then
                    emit_line(out, "static i64 " .. vi.cname .. " = " .. format_i64_lit(vi.init_i64) .. ";")
                else
                    emit_line(out, "static fl_cvar_t " .. vi.cname .. ";")
                end
            end
        end
    end

    emit_line(out, "")
    for i = 1, #proto_sec do emit_line(out, proto_sec[i]) end
    emit_line(out, "")
    for i = 1, #init_sec do emit_line(out, init_sec[i]) end
    emit_line(out, "")
    for i = 1, #body_sec do emit_line(out, body_sec[i]) end

    if is_entry then
        emit_line(out, "")
        for i = 1, #init_pkgs do
            local ip = init_pkgs[i]
            if ip ~= chunk.pkg then
                emit_line(out, "extern void __fl_init_" .. ip .. "(void);")
            end
        end
        emit_line(out, "int main(int argc, char **argv) {")
        emit_line(out, "    flrt_os.flos_runtime_init(argc, argv);")
        for i = 1, #init_pkgs do
            emit_line(out, "    __fl_init_" .. init_pkgs[i] .. "();")
        end
        emit_line(out, "    __fl_init_" .. chunk.pkg .. "();")
        emit_line(out, "    flrt.fl_freeze_init();")
        -- Invoke `main.main()` if defined, else `main.init()`
        local entry_sym = nil
        local entry_tier = "lua"
        local pkg_exports = sctx.sig_reg.pkgs[chunk.pkg] or {}
        if pkg_exports["main"] then
            entry_sym = pkg_exports["main"].csym
            entry_tier = pkg_exports["main"].tier
        elseif pkg_exports["init"] then
            entry_sym = pkg_exports["init"].csym
            entry_tier = pkg_exports["init"].tier
        else
            error(chunk.filename .. ": --entry module must export function main() or init()")
        end
        if entry_tier == "sys" then
            emit_line(out, "    return (int)" .. entry_sym .. "();")
        else
            emit_line(out, "    fl_cvar_t _rc = flrt.fl_first(" .. entry_sym .. "());")
            emit_line(out, "    return flrt.fl_is_int(_rc) ? (int)flrt.fl_unbox_int(_rc) : 0;")
        end
        emit_line(out, "}")
    end

    return table.concat(out, "\n") .. "\n"
end
