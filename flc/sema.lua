package "sema"

local BUILTIN_PKGS = {
    ["string"] = true,
    ["table"]  = true,
    ["io"]     = true,
    ["os"]     = true,
    ["flrt"]   = true,
    ["mem"]    = true,
    ["bit"]    = true,
    ["hal"]    = true,
    ["sys"]    = true,
    ["c"]      = true,
}

-- Built-in function arity table: { min_args, max_args (-1 = vararg), kernel_ok }
local GLOBAL_BUILTINS = {
    ["tostring"] = { min = 1, max = 1,  kern = true  },
    ["tonumber"] = { min = 1, max = 2,  kern = true  },
    ["type"]     = { min = 1, max = 1,  kern = true  },
    ["error"]    = { min = 1, max = 1,  kern = true  },
    ["assert"]   = { min = 1, max = 2,  kern = true  },
    ["pcall"]    = { min = 1, max = -1, kern = true  },
    ["print"]    = { min = 0, max = -1, kern = false },
}

local PKG_BUILTINS = {
    ["string.len"]    = { min = 1, max = 1,  kern = true,  sys_ok = false },
    ["string.sub"]    = { min = 2, max = 3,  kern = true,  sys_ok = false },
    ["string.byte"]   = { min = 1, max = 2,  kern = true,  sys_ok = false },
    ["string.char"]   = { min = 1, max = -1, kern = true,  sys_ok = false },
    ["string.find"]   = { min = 2, max = 4,  kern = true,  sys_ok = false },
    ["string.rep"]    = { min = 2, max = 3,  kern = true,  sys_ok = false },

    ["table.insert"]  = { min = 2, max = 3,  kern = true,  sys_ok = false },
    ["table.remove"]  = { min = 1, max = 2,  kern = true,  sys_ok = false },
    ["table.concat"]  = { min = 1, max = 4,  kern = true,  sys_ok = false },

    ["io.write"]      = { min = 1, max = 1,  kern = false, sys_ok = false },
    ["io.ewrite"]     = { min = 1, max = 1,  kern = false, sys_ok = false },
    ["io.read_file"]  = { min = 1, max = 1,  kern = false, sys_ok = false },
    ["io.write_file"] = { min = 2, max = 2,  kern = false, sys_ok = false },

    ["os.args"]       = { min = 0, max = 0,  kern = false, sys_ok = false },
    ["os.exit"]       = { min = 1, max = 1,  kern = false, sys_ok = false },

    ["flrt.mark"]       = { min = 0, max = 0, kern = true, sys_ok = true },
    ["flrt.release"]    = { min = 1, max = 1, kern = true, sys_ok = true },
    ["flrt.reset"]      = { min = 0, max = 0, kern = true, sys_ok = true },
    ["flrt.arena_used"] = { min = 0, max = 0, kern = true, sys_ok = true },

    ["mem.bss"]              = { min = 1, max = 2, kern = true, sys_ok = true },
    ["mem.cstr"]             = { min = 1, max = 1, kern = true, sys_ok = true },
    ["mem.r8"]               = { min = 1, max = 1, kern = true, sys_ok = true },
    ["mem.r16"]              = { min = 1, max = 1, kern = true, sys_ok = true },
    ["mem.r32"]              = { min = 1, max = 1, kern = true, sys_ok = true },
    ["mem.r64"]              = { min = 1, max = 1, kern = true, sys_ok = true },
    ["mem.s8"]               = { min = 1, max = 1, kern = true, sys_ok = true },
    ["mem.s16"]              = { min = 1, max = 1, kern = true, sys_ok = true },
    ["mem.s32"]              = { min = 1, max = 1, kern = true, sys_ok = true },
    ["mem.w8"]               = { min = 2, max = 2, kern = true, sys_ok = true },
    ["mem.w16"]              = { min = 2, max = 2, kern = true, sys_ok = true },
    ["mem.w32"]              = { min = 2, max = 2, kern = true, sys_ok = true },
    ["mem.w64"]              = { min = 2, max = 2, kern = true, sys_ok = true },
    ["mem.vr8"]              = { min = 1, max = 1, kern = true, sys_ok = true },
    ["mem.vr16"]             = { min = 1, max = 1, kern = true, sys_ok = true },
    ["mem.vr32"]             = { min = 1, max = 1, kern = true, sys_ok = true },
    ["mem.vr64"]             = { min = 1, max = 1, kern = true, sys_ok = true },
    ["mem.vw8"]              = { min = 2, max = 2, kern = true, sys_ok = true },
    ["mem.vw16"]             = { min = 2, max = 2, kern = true, sys_ok = true },
    ["mem.vw32"]             = { min = 2, max = 2, kern = true, sys_ok = true },
    ["mem.vw64"]              = { min = 2, max = 2, kern = true, sys_ok = true },
    ["mem.copy"]             = { min = 3, max = 3, kern = true, sys_ok = true },
    ["mem.move"]             = { min = 3, max = 3, kern = true, sys_ok = true },
    ["mem.fill"]             = { min = 3, max = 3, kern = true, sys_ok = true },
    ["mem.cmp"]              = { min = 3, max = 3, kern = true, sys_ok = true },
    ["mem.atomic_xchg32"]    = { min = 2, max = 2, kern = true, sys_ok = true },
    ["mem.atomic_xchg64"]    = { min = 2, max = 2, kern = true, sys_ok = true },
    ["mem.atomic_cmpxchg32"] = { min = 3, max = 3, kern = true, sys_ok = true },
    ["mem.atomic_cmpxchg64"] = { min = 3, max = 3, kern = true, sys_ok = true },
    ["mem.atomic_add64"]     = { min = 2, max = 2, kern = true, sys_ok = true },
    ["mem.mfence"]           = { min = 0, max = 0, kern = true, sys_ok = true },

    ["bit.ult"]  = { min = 2, max = 2, kern = true, sys_ok = true },
    ["bit.ule"]  = { min = 2, max = 2, kern = true, sys_ok = true },
    ["bit.ugt"]  = { min = 2, max = 2, kern = true, sys_ok = true },
    ["bit.uge"]  = { min = 2, max = 2, kern = true, sys_ok = true },
    ["bit.udiv"] = { min = 2, max = 2, kern = true, sys_ok = true },
    ["bit.umod"] = { min = 2, max = 2, kern = true, sys_ok = true },
    ["bit.shl"]  = { min = 2, max = 2, kern = true, sys_ok = true },
    ["bit.shr"]  = { min = 2, max = 2, kern = true, sys_ok = true },
    ["bit.ashr"] = { min = 2, max = 2, kern = true, sys_ok = true },
    ["bit.u8"]   = { min = 1, max = 1, kern = true, sys_ok = true },
    ["bit.u16"]  = { min = 1, max = 1, kern = true, sys_ok = true },
    ["bit.u32"]  = { min = 1, max = 1, kern = true, sys_ok = true },
    ["bit.i8"]   = { min = 1, max = 1, kern = true, sys_ok = true },
    ["bit.i16"]  = { min = 1, max = 1, kern = true, sys_ok = true },
    ["bit.i32"]  = { min = 1, max = 1, kern = true, sys_ok = true },

    ["hal.sym"]    = { min = 1, max = 1, kern = true, sys_ok = true },
    ["hal.fn_ptr"] = { min = 1, max = 1, kern = true, sys_ok = true },
    ["hal.call0"]  = { min = 1, max = 1, kern = true, sys_ok = true },
    ["hal.call1"]  = { min = 2, max = 2, kern = true, sys_ok = true },
    ["hal.call2"]  = { min = 3, max = 3, kern = true, sys_ok = true },
    ["hal.call3"]  = { min = 4, max = 4, kern = true, sys_ok = true },
    ["hal.call4"]  = { min = 5, max = 5, kern = true, sys_ok = true },
    ["hal.vcall0"] = { min = 1, max = 1, kern = true, sys_ok = true },
    ["hal.vcall1"] = { min = 2, max = 2, kern = true, sys_ok = true },
    ["hal.vcall2"] = { min = 3, max = 3, kern = true, sys_ok = true },
    ["hal.vcall3"] = { min = 4, max = 4, kern = true, sys_ok = true },

    ["sys.call0"]  = { min = 1, max = 1, kern = true, sys_ok = true },
    ["sys.call1"]  = { min = 2, max = 2, kern = true, sys_ok = true },
    ["sys.call2"]  = { min = 3, max = 3, kern = true, sys_ok = true },
    ["sys.call3"]  = { min = 4, max = 4, kern = true, sys_ok = true },
    ["sys.call4"]  = { min = 5, max = 5, kern = true, sys_ok = true },
    ["sys.call5"]  = { min = 6, max = 6, kern = true, sys_ok = true },
    ["sys.call6"]  = { min = 7, max = 7, kern = true, sys_ok = true },
}

local function serr(ctx, line, msg)
    error(ctx.filename .. ":" .. tostring(line or 1) .. ": " .. msg)
end

local function split_tab(line)
    local out = {}
    local n = 0
    local pos = 1
    local len = #line
    while pos <= len + 1 do
        local t = string.find(line, "\t", pos, true)
        if t then
            n = n + 1
            out[n] = string.sub(line, pos, t - 1)
            pos = t + 1
        else
            n = n + 1
            out[n] = string.sub(line, pos, len)
            break
        end
    end
    return out
end

local function split_comma(s)
    local out = {}
    local n = 0
    if #s == 0 then return out end
    local pos = 1
    local len = #s
    while pos <= len do
        local c = string.find(s, ",", pos, true)
        if c then
            n = n + 1
            out[n] = string.sub(s, pos, c - 1)
            pos = c + 1
        else
            n = n + 1
            out[n] = string.sub(s, pos, len)
            break
        end
    end
    return out
end

function new_sig_registry()
    return {
        pkgs = {},     -- pkgs[pkg_name][fn_name] = sig_entry
        pkg_list = {}, -- ordered distinct package names
        npkgs = 0,
    }
end

local function reg_add(reg, pkg, fname, entry)
    if not reg.pkgs[pkg] then
        reg.pkgs[pkg] = {}
        reg.npkgs = reg.npkgs + 1
        reg.pkg_list[reg.npkgs] = pkg
    end
    reg.pkgs[pkg][fname] = entry
end

-- Extract exported signatures of a parsed chunk into `reg`.
function collect_chunk_exports(chunk, reg)
    local pkg = chunk.pkg
    if not reg.pkgs[pkg] then
        reg.pkgs[pkg] = {}
        reg.npkgs = reg.npkgs + 1
        reg.pkg_list[reg.npkgs] = pkg
    end
    local decls = chunk.decls
    for i = 1, #decls do
        local d = decls[i]
        if d.tag == "TopFunc" and not d.is_local then
            local arity = #d.fn.params
            local is_va = d.fn.is_vararg
            if d.sys_sig then
                local cname = d.sys_sig.cname
                if #cname == 0 then cname = d.name end
                reg_add(reg, pkg, d.name, {
                    tier = "sys",
                    pkg = pkg,
                    name = d.name,
                    csym = cname,
                    arity = #d.sys_sig.ptypes,
                    is_vararg = d.sys_sig.is_vararg,
                    ret_t = d.sys_sig.ret_t,
                    ptypes = d.sys_sig.ptypes,
                })
            else
                reg_add(reg, pkg, d.name, {
                    tier = "lua",
                    pkg = pkg,
                    name = d.name,
                    csym = "flp_" .. pkg .. "_" .. d.name,
                    arity = arity,
                    is_vararg = is_va,
                })
            end
        end
    end
end

function serialize_sigs(reg)
    local lines = {}
    local nl = 0
    for pi = 1, reg.npkgs do
        local pkg = reg.pkg_list[pi]
        local fns = reg.pkgs[pkg]
        -- Collect and sort function names deterministically (insertion sort).
        local names = {}
        local nn = 0
        for k, _ in pairs(fns) do
            nn = nn + 1
            names[nn] = k
        end
        for i = 2, nn do
            local key = names[i]
            local j = i - 1
            while j >= 1 and names[j] > key do
                names[j + 1] = names[j]
                j = j - 1
            end
            names[j + 1] = key
        end
        for i = 1, nn do
            local e = fns[names[i]]
            local va_s = "0"
            if e.is_vararg then va_s = "1" end
            if e.tier == "sys" then
                nl = nl + 1
                lines[nl] = "SYS\t" .. pkg .. "\t" .. e.name .. "\t" .. e.csym
                    .. "\t" .. e.ret_t .. "\t" .. va_s .. "\t" .. table.concat(e.ptypes, ",")
            else
                nl = nl + 1
                lines[nl] = "LUA\t" .. pkg .. "\t" .. e.name .. "\t" .. e.csym
                    .. "\t" .. tostring(e.arity) .. "\t" .. va_s
            end
        end
    end
    if nl == 0 then return "" end
    return table.concat(lines, "\n") .. "\n"
end

function load_sigs_text(text, reg)
    local len = #text
    local pos = 1
    while pos <= len do
        local nl = string.find(text, "\n", pos, true)
        local line = ""
        if nl then
            line = string.sub(text, pos, nl - 1)
            pos = nl + 1
        else
            line = string.sub(text, pos, len)
            pos = len + 1
        end
        if #line > 0 and string.byte(line, #line) == 13 then
            line = string.sub(line, 1, #line - 1)
        end
        if #line > 0 then
            local f = split_tab(line)
            if f[1] == "LUA" then
                reg_add(reg, f[2], f[3], {
                    tier = "lua",
                    pkg = f[2],
                    name = f[3],
                    csym = f[4],
                    arity = tonumber(f[5]) or 0,
                    is_vararg = (f[6] == "1"),
                })
            elseif f[1] == "SYS" then
                reg_add(reg, f[2], f[3], {
                    tier = "sys",
                    pkg = f[2],
                    name = f[3],
                    csym = f[4],
                    ret_t = f[5],
                    is_vararg = (f[6] == "1"),
                    ptypes = split_comma(f[7] or ""),
                    arity = #(split_comma(f[7] or "")),
                })
            end
        end
    end
end

local function check_arity(ctx, line, label, min_a, max_a, got_a)
    if max_a >= 0 and min_a == max_a then
        if got_a ~= max_a then
            serr(ctx, line, "argument count mismatch in call to '" .. label .. "': expected "
                .. tostring(max_a) .. ", got " .. tostring(got_a))
        end
        return
    end
    if got_a < min_a then
        serr(ctx, line, "too few arguments to '" .. label .. "': expected at least "
            .. tostring(min_a) .. ", got " .. tostring(got_a))
    end
    if max_a >= 0 and got_a > max_a then
        serr(ctx, line, "too many arguments to '" .. label .. "': expected at most "
            .. tostring(max_a) .. ", got " .. tostring(got_a))
    end
end

local function is_mem_bss_call(e)
    return e and e.tag == "Call"
        and e.callee.tag == "Field"
        and e.callee.base.tag == "Var"
        and e.callee.base.name == "mem"
        and e.callee.field == "bss"
end

function analyze(chunk, sig_reg, mode)
    local is_kernel = (mode == "kernel")
    collect_chunk_exports(chunk, sig_reg)

    local ctx = {
        pkg = chunk.pkg,
        filename = chunk.filename,
        is_kernel = is_kernel,
        sig_reg = sig_reg,
        vars = {},         -- vid -> var_info
        nvars = 0,
        scopes = {},       -- stack of { map = { name -> vid }, fn_node = fn_or_nil, fn_depth = int }
        nscopes = 0,
        loop_depth = 0,
        in_sys_fn = false,
        extern_fns = {},   -- cname -> sig
        c_vars = {},       -- cname -> { kind, cname, vtype, ... }
        ext_refs = {},     -- csym -> sig_entry (external functions actually referenced)
        bss_list = {},     -- static mem.bss descriptors
        nbss = 0,
        anon_fns = {},     -- hoisted anonymous/local closures
        nanon = 0,
        tramp_fns = {},    -- top/local functions referenced as first-class values
    }

    local function new_var(info)
        ctx.nvars = ctx.nvars + 1
        info.vid = ctx.nvars
        ctx.vars[ctx.nvars] = info
        return info
    end

    local function push_scope(fn_node, fn_depth)
        ctx.nscopes = ctx.nscopes + 1
        ctx.scopes[ctx.nscopes] = { map = {}, fn_node = fn_node, fn_depth = fn_depth }
    end

    local function pop_scope()
        ctx.scopes[ctx.nscopes] = nil
        ctx.nscopes = ctx.nscopes - 1
    end

    local function cur_fn_depth()
        return ctx.scopes[ctx.nscopes].fn_depth
    end

    local function cur_fn_node()
        local i = ctx.nscopes
        while i >= 1 do
            if ctx.scopes[i].fn_node then
                return ctx.scopes[i].fn_node
            end
            i = i - 1
        end
        return nil
    end

    local function bind_var(name, info)
        ctx.scopes[ctx.nscopes].map[name] = info.vid
    end

    local function resolve_var(name)
        local i = ctx.nscopes
        while i >= 1 do
            local vid = ctx.scopes[i].map[name]
            if vid then
                local v = ctx.vars[vid]
                local cur_d = cur_fn_depth()
                if v.fn_depth > 0 and v.fn_depth < cur_d then
                    if ctx.in_sys_fn then
                        serr(ctx, v.line, "--@sys function cannot capture upvalue '" .. name .. "'")
                    end
                    v.captured = true
                    -- Thread upvalue through all enclosing dynamic functions `[v.fn_depth + 1 .. cur_d]`
                    for si = 1, ctx.nscopes do
                        local fn_n = ctx.scopes[si].fn_node
                        local fd = ctx.scopes[si].fn_depth
                        if fn_n and fd > v.fn_depth and fd <= cur_d then
                            if not fn_n.upval_map[vid] then
                                local idx = #fn_n.upvals + 1
                                fn_n.upvals[idx] = vid
                                fn_n.upval_map[vid] = idx -- 1-based; C index is idx - 1
                            end
                        end
                    end
                end
                return v
            end
            i = i - 1
        end
        return nil
    end

    -- Root module scope (fn_depth == 0)
    push_scope(nil, 0)

    -- 1. Register pragmas (--@extern, --@extern_var, --@export_var, --@export_bss)
    for i = 1, #chunk.pragmas do
        local p = chunk.pragmas[i]
        if p.kind == "extern" then
            ctx.extern_fns[p.cname] = p
            local vi = new_var({
                kind = "extern_fn",
                name = p.cname,
                csym = p.cname,
                sig = p,
                fn_depth = 0,
                line = p.line,
            })
            bind_var(p.cname, vi)
        elseif p.kind == "extern_var" or p.kind == "export_var" or p.kind == "export_bss" then
            ctx.c_vars[p.cname] = p
            local vi = new_var({
                kind = p.kind,
                name = p.cname,
                csym = p.cname,
                c_meta = p,
                fn_depth = 0,
                is_mutable = (p.kind ~= "export_bss"),
                line = p.line,
            })
            bind_var(p.cname, vi)
        end
    end

    -- 2. Pre-register all TopFunc declarations so mutual recursion at file level works
    --    just like fakelua's function hoisting preprocessor!
    for i = 1, #chunk.decls do
        local d = chunk.decls[i]
        if d.tag == "TopFunc" then
            local tier = "lua"
            local csym = "flp_" .. chunk.pkg .. "_" .. d.name
            local arity = #d.fn.params
            local is_va = d.fn.is_vararg
            if d.is_local then
                csym = "fll_" .. chunk.pkg .. "_" .. tostring(i) .. "_" .. d.name
            end
            if d.sys_sig then
                tier = "sys"
                if #d.sys_sig.ptypes ~= arity or d.sys_sig.is_vararg ~= is_va then
                    serr(ctx, d.line, "--@sys parameter count does not match function '" .. d.name .. "'")
                end
                if d.is_local then
                    if #d.sys_sig.cname > 0 then
                        csym = d.sys_sig.cname
                    else
                        csym = "fls_" .. chunk.pkg .. "_" .. tostring(i) .. "_" .. d.name
                    end
                else
                    if #d.sys_sig.cname > 0 then
                        csym = d.sys_sig.cname
                    else
                        csym = d.name
                    end
                end
            end
            local vi = new_var({
                kind = "top_func",
                tier = tier,
                is_local = d.is_local,
                name = d.name,
                csym = csym,
                arity = arity,
                is_vararg = is_va,
                sys_sig = d.sys_sig,
                fn_node = d.fn,
                fn_depth = 0,
                line = d.line,
            })
            d.var_info = vi
            d.fn.upvals = {}
            d.fn.upval_map = {}
            bind_var(d.name, vi)
        end
    end

    local S = {}

    local function check_func_body(fn_node, fn_depth, is_sys, sys_sig)
        local saved_sys = ctx.in_sys_fn
        local saved_loop = ctx.loop_depth
        ctx.in_sys_fn = is_sys
        ctx.loop_depth = 0

        fn_node.upvals = fn_node.upvals or {}
        fn_node.upval_map = fn_node.upval_map or {}
        fn_node.param_vars = {}

        push_scope(fn_node, fn_depth)
        for i = 1, #fn_node.params do
            local pname = fn_node.params[i]
            local ptype = nil
            if is_sys and sys_sig then
                ptype = sys_sig.ptypes[i]
            end
            local pv = new_var({
                kind = "param",
                name = pname,
                cname = "flp_a" .. tostring(i - 1) .. "_" .. pname,
                ptype = ptype,
                is_sys = is_sys,
                fn_depth = fn_depth,
                captured = false,
                line = fn_node.line,
            })
            fn_node.param_vars[i] = pv
            bind_var(pname, pv)
        end
        if fn_node.is_vararg then
            fn_node.vararg_cname = "flp_varargs"
        end

        S.check_block(fn_node.body)
        pop_scope()

        ctx.in_sys_fn = saved_sys
        ctx.loop_depth = saved_loop
    end

    S.check_call = function(e)
        local args = e.args
        for i = 1, #args do
            S.check_expr(args[i], false)
        end

        local cal = e.callee
        -- 1. Direct identifier call `foo(...)`
        if cal.tag == "Var" then
            local v = resolve_var(cal.name)
            if v then
                cal.resolved_var = v
                if v.kind == "top_func" or v.kind == "local_func" then
                    local min_a = v.arity
                    local max_a = v.arity
                    if v.is_vararg then max_a = -1 end
                    check_arity(ctx, e.line, cal.name, min_a, max_a, #args)
                    e.call_kind = "direct_fn"
                    e.target_var = v
                    return
                elseif v.kind == "extern_fn" then
                    local min_a = #v.sig.ptypes
                    local max_a = min_a
                    if v.sig.is_vararg then max_a = -1 end
                    check_arity(ctx, e.line, cal.name, min_a, max_a, #args)
                    e.call_kind = "extern_fn"
                    e.extern_sig = v.sig
                    return
                else
                    if ctx.in_sys_fn then
                        serr(ctx, e.line, "indirect closure call forbidden in --@sys function; use hal.callN")
                    end
                    e.call_kind = "closure_val"
                    S.check_expr(cal, true)
                    return
                end
            end
            local gb = GLOBAL_BUILTINS[cal.name]
            if gb then
                if ctx.is_kernel and not gb.kern then
                    serr(ctx, e.line, "builtin '" .. cal.name .. "' is unavailable in --mode=kernel")
                end
                if ctx.in_sys_fn then
                    serr(ctx, e.line, "dynamic builtin '" .. cal.name .. "' cannot be called inside --@sys function")
                end
                check_arity(ctx, e.line, cal.name, gb.min, gb.max, #args)
                e.call_kind = "global_builtin"
                e.builtin_name = cal.name
                return
            end
            serr(ctx, cal.line, "undeclared function '" .. cal.name .. "'")
        end

        -- 2. Qualified package/builtin call `pkg.fn(...)`
        if cal.tag == "Field" and cal.base.tag == "Var" then
            local pfx = cal.base.name
            local fnm = cal.field
            local local_base = resolve_var(pfx)
            if not local_base then
                if pfx == "c" then
                    local esig = ctx.extern_fns[fnm]
                    if not esig then
                        serr(ctx, e.line, "undeclared --@extern function 'c." .. fnm .. "'")
                    end
                    local min_a = #esig.ptypes
                    local max_a = min_a
                    if esig.is_vararg then max_a = -1 end
                    check_arity(ctx, e.line, "c." .. fnm, min_a, max_a, #args)
                    e.call_kind = "extern_fn"
                    e.extern_sig = esig
                    return
                end

                local full_b = pfx .. "." .. fnm
                local pb = PKG_BUILTINS[full_b]
                if pb then
                    if ctx.is_kernel and not pb.kern then
                        serr(ctx, e.line, "builtin '" .. full_b .. "' is unavailable in --mode=kernel")
                    end
                    if ctx.in_sys_fn and not pb.sys_ok then
                        serr(ctx, e.line, "dynamic builtin '" .. full_b .. "' cannot be used in --@sys function")
                    end
                    check_arity(ctx, e.line, full_b, pb.min, pb.max, #args)
                    if full_b == "hal.sym" then
                        if args[1].tag ~= "Str" then
                            serr(ctx, e.line, "hal.sym requires a string literal symbol name")
                        end
                    elseif full_b == "mem.cstr" then
                        if args[1].tag ~= "Str" then
                            serr(ctx, e.line, "mem.cstr requires a string literal")
                        end
                    elseif full_b == "hal.fn_ptr" then
                        local a1 = args[1]
                        if a1.tag == "Var" and a1.resolved_var and a1.resolved_var.tier == "sys" then
                            e.fn_ptr_sym = a1.resolved_var.csym
                        elseif a1.tag == "Field" and a1.ext_sig and a1.ext_sig.tier == "sys" then
                            e.fn_ptr_sym = a1.ext_sig.csym
                            ctx.ext_refs[a1.ext_sig.csym] = a1.ext_sig
                        else
                            serr(ctx, e.line, "hal.fn_ptr requires a --@sys function reference")
                        end
                    end
                    e.call_kind = "pkg_builtin"
                    e.builtin_name = full_b
                    return
                end

                -- Same-package qualified call `cur_pkg.fn(...)` or external package `other_pkg.fn(...)`
                local pkg_tbl = ctx.sig_reg.pkgs[pfx]
                if pkg_tbl then
                    local sig = pkg_tbl[fnm]
                    if not sig then
                        serr(ctx, e.line, "package '" .. pfx .. "' has no exported function '" .. fnm .. "'")
                    end
                    local min_a = sig.arity
                    local max_a = sig.arity
                    if sig.is_vararg then max_a = -1 end
                    check_arity(ctx, e.line, full_b, min_a, max_a, #args)
                    if pfx ~= ctx.pkg then
                        ctx.ext_refs[sig.csym] = sig
                    end
                    e.call_kind = "ext_pkg_fn"
                    e.ext_sig = sig
                    return
                end

                if BUILTIN_PKGS[pfx] then
                    serr(ctx, e.line, "unknown builtin '" .. full_b .. "'")
                end
                serr(ctx, e.line, "undeclared identifier or unknown package '" .. pfx .. "'")
            end
        end

        -- 3. General expression call `tbl.fn(...)` / `(expr)(...)`
        if ctx.in_sys_fn then
            serr(ctx, e.line, "dynamic table/closure call forbidden in --@sys function")
        end
        S.check_expr(cal, true)
        e.call_kind = "closure_val"
    end

    S.check_expr = function(e, as_value)
        local tag = e.tag
        if tag == "Nil" or tag == "Bool" or tag == "Int" then
            return
        elseif tag == "Float" then
            serr(ctx, e.line, "floating-point literal '" .. e.raw .. "' is forbidden in bare-metal fakelua (use integer math)")
        elseif tag == "Str" then
            if ctx.in_sys_fn and as_value then
                -- Allowed directly as `cstr` argument or `mem.cstr`/`hal.sym`; allowed as raw address
            end
            return
        elseif tag == "Vararg" then
            local fn_n = cur_fn_node()
            if not fn_n or not fn_n.is_vararg then
                serr(ctx, e.line, "cannot use '...' outside a vararg function")
            end
            return
        elseif tag == "Var" then
            local v = resolve_var(e.name)
            if not v then
                serr(ctx, e.line, "undeclared identifier '" .. e.name .. "' (all locals must be declared)")
            end
            e.resolved_var = v
            if as_value and (v.kind == "top_func" or v.kind == "local_func") then
                if v.tier == "lua" then
                    v.needs_tramp = true
                    ctx.tramp_fns[v.vid] = v
                end
            end
            return
        elseif tag == "Paren" then
            S.check_expr(e.expr, true)
            return
        elseif tag == "UnOp" then
            if ctx.in_sys_fn and e.op == "#" then
                serr(ctx, e.line, "'#' length operator is unavailable in --@sys function")
            end
            S.check_expr(e.expr, true)
            return
        elseif tag == "BinOp" then
            if e.op == "/" and ctx.is_kernel then
                serr(ctx, e.line, "float division '/' is forbidden in --mode=kernel; use '//' integer division")
            end
            if ctx.in_sys_fn and (e.op == ".." or e.op == "^") then
                serr(ctx, e.line, "operator '" .. e.op .. "' is unavailable in --@sys function")
            end
            S.check_expr(e.lhs, true)
            S.check_expr(e.rhs, true)
            return
        elseif tag == "Field" then
            if e.base.tag == "Var" and not resolve_var(e.base.name) then
                local pfx = e.base.name
                local pkg_tbl = ctx.sig_reg.pkgs[pfx]
                if pkg_tbl and pkg_tbl[e.field] then
                    e.ext_sig = pkg_tbl[e.field]
                    return
                end
            end
            if ctx.in_sys_fn then
                serr(ctx, e.line, "table field access is unavailable in --@sys function (use mem.r64/w64)")
            end
            S.check_expr(e.base, true)
            return
        elseif tag == "Index" then
            if ctx.in_sys_fn then
                serr(ctx, e.line, "table indexing is unavailable in --@sys function (use mem.r*/w*)")
            end
            S.check_expr(e.base, true)
            S.check_expr(e.idx, true)
            return
        elseif tag == "Table" then
            if ctx.in_sys_fn then
                serr(ctx, e.line, "table constructor is unavailable in --@sys function")
            end
            for i = 1, #e.fields do
                local f = e.fields[i]
                if f.kind == "expr_key" then
                    S.check_expr(f.key, true)
                end
                S.check_expr(f.val, true)
            end
            return
        elseif tag == "FuncDef" then
            if ctx.in_sys_fn then
                serr(ctx, e.line, "anonymous closure is unavailable in --@sys function")
            end
            ctx.nanon = ctx.nanon + 1
            e.anon_id = ctx.nanon
            e.csym = "fla_" .. ctx.pkg .. "_" .. tostring(e.anon_id)
            ctx.anon_fns[ctx.nanon] = e
            check_func_body(e, cur_fn_depth() + 1, false, nil)
            return
        elseif tag == "Call" then
            S.check_call(e)
            return
        elseif tag == "MethodCall" then
            if ctx.in_sys_fn then
                serr(ctx, e.line, "colon method call is unavailable in --@sys function")
            end
            S.check_expr(e.recv, true)
            for i = 1, #e.args do
                S.check_expr(e.args[i], true)
            end
            return
        end
        serr(ctx, e.line, "unhandled expression tag '" .. tostring(tag) .. "'")
    end

    local function check_lvalue(lv, line)
        if lv.tag == "Var" then
            local v = resolve_var(lv.name)
            if not v then
                serr(ctx, line, "assignment to undeclared variable '" .. lv.name .. "' (use 'local')")
            end
            if v.kind == "top_func" or v.kind == "extern_fn" or v.kind == "bss_buf" or v.kind == "export_bss" then
                serr(ctx, line, "cannot reassign constant symbol '" .. lv.name .. "'")
            end
            if v.kind == "top_var" and not v.is_mutable then
                serr(ctx, line, "file-level local '" .. lv.name .. "' is const in fakelua (add --@var above declaration for mutable module state)")
            end
            lv.resolved_var = v
            return
        elseif lv.tag == "Field" then
            if ctx.in_sys_fn then
                serr(ctx, line, "table field assignment unavailable in --@sys function")
            end
            S.check_expr(lv.base, true)
            return
        elseif lv.tag == "Index" then
            if ctx.in_sys_fn then
                serr(ctx, line, "table index assignment unavailable in --@sys function")
            end
            S.check_expr(lv.base, true)
            S.check_expr(lv.idx, true)
            return
        end
        serr(ctx, line, "invalid assignment target")
    end

    S.check_block = function(stmts)
        push_scope(nil, cur_fn_depth())
        for i = 1, #stmts do
            local s = stmts[i]
            local st_tag = s.tag
            if st_tag == "LocalVars" then
                for ri = 1, #s.rhs do
                    S.check_expr(s.rhs[ri], true)
                end
                s.var_infos = {}
                for ni = 1, #s.names do
                    local nm = s.names[ni]
                    local vi = new_var({
                        kind = "local",
                        name = nm,
                        cname = "flv_" .. tostring(ctx.nvars + 1) .. "_" .. nm,
                        is_sys = ctx.in_sys_fn,
                        fn_depth = cur_fn_depth(),
                        captured = false,
                        line = s.line,
                    })
                    s.var_infos[ni] = vi
                    bind_var(nm, vi)
                end
            elseif st_tag == "LocalFunc" then
                if ctx.in_sys_fn then
                    serr(ctx, s.line, "nested local function unavailable inside --@sys function")
                end
                ctx.nanon = ctx.nanon + 1
                s.fn.anon_id = ctx.nanon
                s.fn.csym = "fla_" .. ctx.pkg .. "_" .. tostring(s.fn.anon_id)
                ctx.anon_fns[ctx.nanon] = s.fn
                -- Bind name BEFORE checking body so recursive local functions work!
                local vi = new_var({
                    kind = "local",
                    name = s.name,
                    cname = "flv_" .. tostring(ctx.nvars + 1) .. "_" .. s.name,
                    is_sys = false,
                    fn_depth = cur_fn_depth(),
                    captured = false,
                    line = s.line,
                })
                s.var_info = vi
                bind_var(s.name, vi)
                check_func_body(s.fn, cur_fn_depth() + 1, false, nil)
            elseif st_tag == "Assign" then
                for ri = 1, #s.rhs do
                    S.check_expr(s.rhs[ri], true)
                end
                for li = 1, #s.lhs do
                    check_lvalue(s.lhs[li], s.line)
                end
            elseif st_tag == "CallStmt" then
                S.check_expr(s.call, false)
            elseif st_tag == "If" then
                for bi = 1, #s.branches do
                    local br = s.branches[bi]
                    S.check_expr(br.cond, true)
                    S.check_block(br.body)
                end
                if s.else_body then
                    S.check_block(s.else_body)
                end
            elseif st_tag == "While" then
                S.check_expr(s.cond, true)
                ctx.loop_depth = ctx.loop_depth + 1
                S.check_block(s.body)
                ctx.loop_depth = ctx.loop_depth - 1
            elseif st_tag == "Repeat" then
                ctx.loop_depth = ctx.loop_depth + 1
                S.check_repeat(s)
                ctx.loop_depth = ctx.loop_depth - 1
            elseif st_tag == "ForNum" then
                S.check_expr(s.start_e, true)
                S.check_expr(s.stop_e, true)
                if s.step_e then
                    S.check_expr(s.step_e, true)
                end
                ctx.loop_depth = ctx.loop_depth + 1
                push_scope(nil, cur_fn_depth())
                local iv = new_var({
                    kind = "local",
                    name = s.var,
                    cname = "flv_" .. tostring(ctx.nvars + 1) .. "_" .. s.var,
                    is_sys = ctx.in_sys_fn,
                    fn_depth = cur_fn_depth(),
                    captured = false,
                    line = s.line,
                })
                s.var_info = iv
                bind_var(s.var, iv)
                S.check_block(s.body)
                pop_scope()
                ctx.loop_depth = ctx.loop_depth - 1
            elseif st_tag == "ForIn" then
                if ctx.in_sys_fn then
                    serr(ctx, s.line, "generic 'for .. in' is unavailable in --@sys function (use numeric for)")
                end
                if #s.iters == 1 and s.iters[1].tag == "Call" and s.iters[1].callee.tag == "Var" then
                    local iname = s.iters[1].callee.name
                    if iname == "pairs" or iname == "ipairs" then
                        check_arity(ctx, s.line, iname, 1, 1, #s.iters[1].args)
                        S.check_expr(s.iters[1].args[1], true)
                        s.iter_kind = iname
                        s.iter_tbl = s.iters[1].args[1]
                    else
                        for ri = 1, #s.iters do S.check_expr(s.iters[ri], true) end
                        s.iter_kind = "custom"
                    end
                else
                    for ri = 1, #s.iters do S.check_expr(s.iters[ri], true) end
                    s.iter_kind = "custom"
                end
                ctx.loop_depth = ctx.loop_depth + 1
                push_scope(nil, cur_fn_depth())
                s.var_infos = {}
                for vi_i = 1, #s.vars do
                    local nm = s.vars[vi_i]
                    local iv = new_var({
                        kind = "local",
                        name = nm,
                        cname = "flv_" .. tostring(ctx.nvars + 1) .. "_" .. nm,
                        is_sys = false,
                        fn_depth = cur_fn_depth(),
                        captured = false,
                        line = s.line,
                    })
                    s.var_infos[vi_i] = iv
                    bind_var(nm, iv)
                end
                S.check_block(s.body)
                pop_scope()
                ctx.loop_depth = ctx.loop_depth - 1
            elseif st_tag == "Do" then
                S.check_block(s.body)
            elseif st_tag == "Break" or st_tag == "Continue" then
                if ctx.loop_depth <= 0 then
                    serr(ctx, s.line, "'" .. string.sub(st_tag, 1, 1) .. string.sub(st_tag, 2, #st_tag) .. "' outside loop")
                end
            elseif st_tag == "Goto" or st_tag == "Label" then
                -- Allowed in both Tier-A and Tier-B
            elseif st_tag == "Return" then
                if ctx.in_sys_fn and #s.vals > 1 then
                    serr(ctx, s.line, "--@sys function supports at most 1 return value")
                end
                for ri = 1, #s.vals do
                    S.check_expr(s.vals[ri], true)
                end
            else
                serr(ctx, s.line, "unknown statement tag '" .. tostring(st_tag) .. "'")
            end
        end
        pop_scope()
    end

    S.check_repeat = function(s)
        -- Evaluate body and until-condition in the same lexical scope without double-walking!
        push_scope(nil, cur_fn_depth())
        for i = 1, #s.body do
            local sub = s.body[i]
            if sub.tag == "LocalVars" then
                for ri = 1, #sub.rhs do S.check_expr(sub.rhs[ri], true) end
                sub.var_infos = {}
                for ni = 1, #sub.names do
                    local nm = sub.names[ni]
                    local vi = new_var({
                        kind = "local",
                        name = nm,
                        cname = "flv_" .. tostring(ctx.nvars + 1) .. "_" .. nm,
                        is_sys = ctx.in_sys_fn,
                        fn_depth = cur_fn_depth(),
                        captured = false,
                        line = sub.line,
                    })
                    sub.var_infos[ni] = vi
                    bind_var(nm, vi)
                end
            else
                S.check_block({ sub })
            end
        end
        S.check_expr(s.cond, true)
        pop_scope()
    end

    -- 3. Walk top-level declarations in source order
    for i = 1, #chunk.decls do
        local d = chunk.decls[i]
        if d.tag == "TopVars" then
            if #d.names == 1 and #d.rhs == 1 and is_mem_bss_call(d.rhs[1]) then
                local args = d.rhs[1].args
                if #args < 1 or #args > 2 or args[1].tag ~= "Int" then
                    serr(ctx, d.line, "mem.bss(size [, align]) requires constant integer size")
                end
                local sz = args[1].ival
                local al = 16
                if #args == 2 then
                    if args[2].tag ~= "Int" then
                        serr(ctx, d.line, "mem.bss align must be a constant integer")
                    end
                    al = args[2].ival
                end
                ctx.nbss = ctx.nbss + 1
                local bsym = "_fl_bss_" .. chunk.pkg .. "_" .. tostring(ctx.nbss)
                ctx.bss_list[ctx.nbss] = { csym = bsym, size = sz, align = al }
                local vi = new_var({
                    kind = "bss_buf",
                    name = d.names[1],
                    csym = bsym,
                    bss_size = sz,
                    bss_align = al,
                    fn_depth = 0,
                    line = d.line,
                })
                d.var_infos = { vi }
                d.is_bss = true
                bind_var(d.names[1], vi)
            else
                for ri = 1, #d.rhs do
                    S.check_expr(d.rhs[ri], true)
                end
                d.var_infos = {}
                for ni = 1, #d.names do
                    local nm = d.names[ni]
                    local const_int = nil
                    if not d.is_mutable and #d.names == #d.rhs and d.rhs[ni] and d.rhs[ni].tag == "Int" then
                        const_int = d.rhs[ni].ival
                    end
                    local vi = new_var({
                        kind = "top_var",
                        name = nm,
                        cname = "flg_" .. chunk.pkg .. "_" .. tostring(ctx.nvars + 1) .. "_" .. nm,
                        is_mutable = d.is_mutable,
                        const_int = const_int,
                        rhs_is_int = (d.rhs[ni] ~= nil and d.rhs[ni].tag == "Int"),
                        rhs_ival = (d.rhs[ni] ~= nil and d.rhs[ni].tag == "Int") and d.rhs[ni].ival or 0,
                        fn_depth = 0,
                        line = d.line,
                    })
                    d.var_infos[ni] = vi
                    bind_var(nm, vi)
                end
            end
        elseif d.tag == "TopFunc" then
            check_func_body(d.fn, 1, d.var_info.tier == "sys", d.sys_sig)
        elseif d.tag == "TopTableFunc" then
            local tv = resolve_var(d.tbl_name)
            if not tv or tv.kind ~= "top_var" then
                serr(ctx, d.line, "table '" .. d.tbl_name .. "' must be declared as a file-level local before defining '" .. d.tbl_name .. "." .. d.field .. "'")
            end
            d.tbl_var = tv
            ctx.nanon = ctx.nanon + 1
            d.fn.anon_id = ctx.nanon
            d.fn.csym = "fla_" .. ctx.pkg .. "_" .. tostring(d.fn.anon_id)
            ctx.anon_fns[ctx.nanon] = d.fn
            check_func_body(d.fn, 1, false, nil)
        end
    end

    pop_scope()
    return ctx
end
