package "parser"

local BIN_PREC = {
    ["or"]  = 1,
    ["and"] = 2,
    ["<"]   = 3,
    [">"]   = 3,
    ["<="]  = 3,
    [">="]  = 3,
    ["~="]  = 3,
    ["=="]  = 3,
    ["|"]   = 4,
    ["~"]   = 5,
    ["&"]   = 6,
    ["<<"]  = 7,
    [">>"]  = 7,
    [".."]  = 8,
    ["+"]   = 9,
    ["-"]   = 9,
    ["*"]   = 10,
    ["/"]   = 10,
    ["//"]  = 10,
    ["%"]   = 10,
    ["^"]   = 12,
}

local RIGHT_ASSOC = {
    [".."] = true,
    ["^"]  = true,
}

local BLOCK_END_KW = {
    ["end"]    = true,
    ["else"]   = true,
    ["elseif"] = true,
    ["until"]  = true,
}

local function perr(st, tok_item, msg)
    local t = tok_item or st.tokens[st.pos]
    error(st.filename .. ":" .. tostring(t.line) .. ":" .. tostring(t.col) .. ": " .. msg)
end

local function cur(st)
    return st.tokens[st.pos]
end

local function peek(st, offset)
    local idx = st.pos + offset
    if idx > st.ntok then
        return st.tokens[st.ntok]
    end
    return st.tokens[idx]
end

local function adv(st)
    local t = st.tokens[st.pos]
    if st.pos < st.ntok then
        st.pos = st.pos + 1
    end
    return t
end

local function match_kw(st, kw)
    local t = st.tokens[st.pos]
    if t.kind == "kw" and t.val == kw then
        adv(st)
        return true
    end
    return false
end

local function expect_kw(st, kw)
    local t = st.tokens[st.pos]
    if t.kind ~= "kw" or t.val ~= kw then
        perr(st, t, "expected keyword '" .. kw .. "', got '" .. t.val .. "'")
    end
    return adv(st)
end

local function match_punct(st, p)
    local t = st.tokens[st.pos]
    if t.kind == "punct" and t.val == p then
        adv(st)
        return true
    end
    return false
end

local function expect_punct(st, p)
    local t = st.tokens[st.pos]
    if t.kind ~= "punct" or t.val ~= p then
        perr(st, t, "expected '" .. p .. "', got '" .. t.val .. "'")
    end
    return adv(st)
end

local function expect_ident(st)
    local t = st.tokens[st.pos]
    if t.kind ~= "ident" then
        perr(st, t, "expected identifier, got '" .. t.val .. "'")
    end
    return adv(st).val
end

-- Forward declarations via local table container so mutual recursion is clean
-- and strictly compliant with fakelua's no-implicit-globals rule.
local P = {}

local function parse_parlist(st)
    local params = {}
    local np = 0
    local is_vararg = false
    if cur(st).kind == "punct" and cur(st).val == ")" then
        return params, false
    end
    while true do
        local t = cur(st)
        if t.kind == "punct" and t.val == "..." then
            adv(st)
            is_vararg = true
            break
        end
        np = np + 1
        params[np] = expect_ident(st)
        if not match_punct(st, ",") then
            break
        end
    end
    return params, is_vararg
end

local function parse_funcbody(st, line)
    expect_punct(st, "(")
    local params, is_vararg = parse_parlist(st)
    expect_punct(st, ")")
    local body = P.parse_block(st)
    expect_kw(st, "end")
    return {
        tag = "FuncDef",
        params = params,
        is_vararg = is_vararg,
        body = body,
        line = line,
    }
end

local function parse_table_ctor(st)
    local t0 = expect_punct(st, "{")
    local fields = {}
    local nf = 0
    while not (cur(st).kind == "punct" and cur(st).val == "}") do
        local ft = cur(st)
        if ft.kind == "punct" and ft.val == "[" then
            adv(st)
            local kexp = P.parse_expr(st, 0)
            expect_punct(st, "]")
            expect_punct(st, "=")
            local vexp = P.parse_expr(st, 0)
            nf = nf + 1
            fields[nf] = { kind = "expr_key", key = kexp, val = vexp, line = ft.line }
        elseif ft.kind == "ident" and peek(st, 1).kind == "punct" and peek(st, 1).val == "=" then
            local kname = adv(st).val
            adv(st) -- '='
            local vexp = P.parse_expr(st, 0)
            nf = nf + 1
            fields[nf] = { kind = "name_key", key = kname, val = vexp, line = ft.line }
        else
            local vexp = P.parse_expr(st, 0)
            nf = nf + 1
            fields[nf] = { kind = "list_val", val = vexp, line = ft.line }
        end
        if not match_punct(st, ",") and not match_punct(st, ";") then
            break
        end
    end
    expect_punct(st, "}")
    return { tag = "Table", fields = fields, line = t0.line }
end

local function parse_call_args(st)
    local t = cur(st)
    if t.kind == "punct" and t.val == "(" then
        adv(st)
        local args = {}
        local na = 0
        if not (cur(st).kind == "punct" and cur(st).val == ")") then
            while true do
                na = na + 1
                args[na] = P.parse_expr(st, 0)
                if not match_punct(st, ",") then
                    break
                end
            end
        end
        expect_punct(st, ")")
        return args
    elseif t.kind == "str" then
        adv(st)
        return { { tag = "Str", val = t.val, line = t.line } }
    elseif t.kind == "punct" and t.val == "{" then
        return { parse_table_ctor(st) }
    end
    perr(st, t, "expected function arguments")
    return {}
end

local function parse_prefix_expr(st)
    local t = cur(st)
    local base = nil
    if t.kind == "ident" then
        adv(st)
        base = { tag = "Var", name = t.val, line = t.line, col = t.col }
    elseif t.kind == "punct" and t.val == "(" then
        adv(st)
        local inner = P.parse_expr(st, 0)
        expect_punct(st, ")")
        base = { tag = "Paren", expr = inner, line = t.line }
    else
        perr(st, t, "unexpected token '" .. t.val .. "' in expression")
    end

    while true do
        local nt = cur(st)
        if nt.kind == "punct" and nt.val == "." then
            adv(st)
            local fname = expect_ident(st)
            base = { tag = "Field", base = base, field = fname, line = nt.line }
        elseif nt.kind == "punct" and nt.val == "[" then
            adv(st)
            local kexp = P.parse_expr(st, 0)
            expect_punct(st, "]")
            base = { tag = "Index", base = base, idx = kexp, line = nt.line }
        elseif nt.kind == "punct" and nt.val == ":" then
            adv(st)
            local mname = expect_ident(st)
            local args = parse_call_args(st)
            base = { tag = "MethodCall", recv = base, method = mname, args = args, line = nt.line }
        elseif (nt.kind == "punct" and (nt.val == "(" or nt.val == "{")) or nt.kind == "str" then
            local args = parse_call_args(st)
            base = { tag = "Call", callee = base, args = args, line = nt.line }
        else
            break
        end
    end
    return base
end

local function parse_primary(st)
    local t = cur(st)
    if t.kind == "kw" then
        if t.val == "nil" then
            adv(st)
            return { tag = "Nil", line = t.line }
        elseif t.val == "true" then
            adv(st)
            return { tag = "Bool", val = true, line = t.line }
        elseif t.val == "false" then
            adv(st)
            return { tag = "Bool", val = false, line = t.line }
        elseif t.val == "function" then
            adv(st)
            return parse_funcbody(st, t.line)
        elseif t.val == "not" then
            adv(st)
            local sub = P.parse_expr(st, 11)
            return { tag = "UnOp", op = "not", expr = sub, line = t.line }
        end
    elseif t.kind == "int" then
        adv(st)
        return { tag = "Int", ival = t.ival, raw = t.raw, is_hex = t.is_hex, line = t.line, col = t.col }
    elseif t.kind == "float" then
        adv(st)
        return { tag = "Float", raw = t.raw, line = t.line, col = t.col }
    elseif t.kind == "str" then
        adv(st)
        return { tag = "Str", val = t.val, line = t.line }
    elseif t.kind == "punct" and t.val == "..." then
        adv(st)
        return { tag = "Vararg", line = t.line }
    elseif t.kind == "punct" and t.val == "{" then
        return parse_table_ctor(st)
    elseif t.kind == "op" and (t.val == "-" or t.val == "#" or t.val == "~") then
        adv(st)
        local sub = P.parse_expr(st, 11)
        return { tag = "UnOp", op = t.val, expr = sub, line = t.line }
    end
    return parse_prefix_expr(st)
end

function P.parse_expr(st, min_prec)
    local lhs = parse_primary(st)
    while true do
        local t = cur(st)
        local op = nil
        if t.kind == "op" or (t.kind == "kw" and (t.val == "and" or t.val == "or")) then
            op = t.val
        end
        if not op then
            break
        end
        local prec = BIN_PREC[op]
        if not prec or prec <= min_prec then
            break
        end
        adv(st)
        local next_min = prec
        if RIGHT_ASSOC[op] then
            next_min = prec - 1
        end
        local rhs = P.parse_expr(st, next_min)
        lhs = { tag = "BinOp", op = op, lhs = lhs, rhs = rhs, line = t.line }
    end
    return lhs
end

local function parse_explist(st)
    local list = {}
    local n = 1
    list[1] = P.parse_expr(st, 0)
    while match_punct(st, ",") do
        n = n + 1
        list[n] = P.parse_expr(st, 0)
    end
    return list
end

local function parse_namelist(st)
    local names = {}
    local n = 1
    names[1] = expect_ident(st)
    -- Optional Lua 5.4 `<const>` / `<close>` attribute syntax
    if cur(st).kind == "op" and cur(st).val == "<" then
        adv(st); expect_ident(st)
        if cur(st).kind ~= "op" or cur(st).val ~= ">" then
            perr(st, cur(st), "expected '>' after attribute")
        end
        adv(st)
    end
    while match_punct(st, ",") do
        n = n + 1
        names[n] = expect_ident(st)
        if cur(st).kind == "op" and cur(st).val == "<" then
            adv(st); expect_ident(st)
            if cur(st).kind ~= "op" or cur(st).val ~= ">" then
                perr(st, cur(st), "expected '>' after attribute")
            end
            adv(st)
        end
    end
    return names
end

local function parse_if_stmt(st)
    local t0 = expect_kw(st, "if")
    local branches = {}
    local nb = 1
    local cond0 = P.parse_expr(st, 0)
    expect_kw(st, "then")
    local body0 = P.parse_block(st)
    branches[1] = { cond = cond0, body = body0 }

    while match_kw(st, "elseif") do
        local c = P.parse_expr(st, 0)
        expect_kw(st, "then")
        local b = P.parse_block(st)
        nb = nb + 1
        branches[nb] = { cond = c, body = b }
    end

    local else_body = nil
    if match_kw(st, "else") then
        else_body = P.parse_block(st)
    end
    expect_kw(st, "end")
    return { tag = "If", branches = branches, else_body = else_body, line = t0.line }
end

local function parse_for_stmt(st)
    local t0 = expect_kw(st, "for")
    local first_name = expect_ident(st)
    if match_punct(st, "=") then
        local start_e = P.parse_expr(st, 0)
        expect_punct(st, ",")
        local stop_e = P.parse_expr(st, 0)
        local step_e = nil
        if match_punct(st, ",") then
            step_e = P.parse_expr(st, 0)
        end
        expect_kw(st, "do")
        local body = P.parse_block(st)
        expect_kw(st, "end")
        return {
            tag = "ForNum",
            var = first_name,
            start_e = start_e,
            stop_e = stop_e,
            step_e = step_e,
            body = body,
            line = t0.line,
        }
    end

    local vars = { first_name }
    local nv = 1
    while match_punct(st, ",") do
        nv = nv + 1
        vars[nv] = expect_ident(st)
    end
    expect_kw(st, "in")
    local iters = parse_explist(st)
    expect_kw(st, "do")
    local body = P.parse_block(st)
    expect_kw(st, "end")
    return {
        tag = "ForIn",
        vars = vars,
        iters = iters,
        body = body,
        line = t0.line,
    }
end

local function is_lvalue(e)
    return e.tag == "Var" or e.tag == "Field" or e.tag == "Index"
end

local function parse_stmt(st)
    local t = cur(st)
    -- Skip stray pragmas inside blocks
    while t.kind == "pragma" do
        adv(st)
        t = cur(st)
    end

    if t.kind == "punct" and t.val == ";" then
        adv(st)
        return nil
    elseif t.kind == "punct" and t.val == "::" then
        adv(st)
        local lname = expect_ident(st)
        expect_punct(st, "::")
        return { tag = "Label", name = lname, line = t.line }
    elseif t.kind == "kw" then
        local kw = t.val
        if kw == "if" then
            return parse_if_stmt(st)
        elseif kw == "while" then
            adv(st)
            local cond = P.parse_expr(st, 0)
            expect_kw(st, "do")
            local body = P.parse_block(st)
            expect_kw(st, "end")
            return { tag = "While", cond = cond, body = body, line = t.line }
        elseif kw == "repeat" then
            adv(st)
            local body = P.parse_block(st)
            expect_kw(st, "until")
            local cond = P.parse_expr(st, 0)
            return { tag = "Repeat", body = body, cond = cond, line = t.line }
        elseif kw == "for" then
            return parse_for_stmt(st)
        elseif kw == "do" then
            adv(st)
            local body = P.parse_block(st)
            expect_kw(st, "end")
            return { tag = "Do", body = body, line = t.line }
        elseif kw == "break" then
            adv(st)
            return { tag = "Break", line = t.line }
        elseif kw == "continue" then
            adv(st)
            return { tag = "Continue", line = t.line }
        elseif kw == "goto" then
            adv(st)
            local lname = expect_ident(st)
            return { tag = "Goto", name = lname, line = t.line }
        elseif kw == "local" then
            adv(st)
            if match_kw(st, "function") then
                local fname = expect_ident(st)
                local fn = parse_funcbody(st, t.line)
                return { tag = "LocalFunc", name = fname, fn = fn, line = t.line }
            end
            local names = parse_namelist(st)
            local rhs = {}
            if match_punct(st, "=") then
                rhs = parse_explist(st)
            end
            return { tag = "LocalVars", names = names, rhs = rhs, line = t.line }
        elseif kw == "return" then
            adv(st)
            local vals = {}
            local nt = cur(st)
            if nt.kind ~= "eof"
                and not (nt.kind == "kw" and BLOCK_END_KW[nt.val])
                and not (nt.kind == "punct" and nt.val == ";") then
                vals = parse_explist(st)
            end
            match_punct(st, ";")
            return { tag = "Return", vals = vals, line = t.line }
        else
            perr(st, t, "unexpected keyword '" .. kw .. "' in statement")
        end
    end

    local e0 = parse_prefix_expr(st)
    if e0.tag == "Call" or e0.tag == "MethodCall" then
        return { tag = "CallStmt", call = e0, line = e0.line }
    end
    if not is_lvalue(e0) then
        perr(st, t, "invalid assignment target or statement")
    end
    local lhs = { e0 }
    local nl = 1
    while match_punct(st, ",") do
        local ei = parse_prefix_expr(st)
        if not is_lvalue(ei) then
            perr(st, cur(st), "invalid assignment target")
        end
        nl = nl + 1
        lhs[nl] = ei
    end
    expect_punct(st, "=")
    local rhs = parse_explist(st)
    return { tag = "Assign", lhs = lhs, rhs = rhs, line = e0.line }
end

function P.parse_block(st)
    local stmts = {}
    local ns = 0
    while true do
        local t = cur(st)
        if t.kind == "eof" then
            break
        end
        if t.kind == "kw" and BLOCK_END_KW[t.val] then
            break
        end
        local s = parse_stmt(st)
        if s then
            ns = ns + 1
            stmts[ns] = s
            if s.tag == "Return" then
                break
            end
        end
    end
    return stmts
end

-- Parse top-level fakelua file:
--   1. Must begin with `package "name"` or `package = "name"` (pragmas allowed before/after).
--   2. Top-level allows only pragmas, `local` declarations, and `function` / `local function`.
function parse_chunk(tokens, filename)
    local st = {
        tokens = tokens,
        ntok = #tokens,
        pos = 1,
        filename = filename,
    }

    local pragmas = {}
    local nprag = 0
    local pending_sys = nil
    local pending_var = false

    while cur(st).kind == "pragma" do
        local pt = adv(st)
        local pr = ast.parse_pragma(pt.val, filename, pt.line)
        nprag = nprag + 1
        pragmas[nprag] = pr
    end

    -- Package header: `package "name"`, `package("name")`, or `package = "name"`
    local pkg_name = nil
    local t0 = cur(st)
    if t0.kind == "ident" and t0.val == "package" then
        adv(st)
        if match_punct(st, "=") then
            local ts = cur(st)
            if ts.kind ~= "str" then
                perr(st, ts, "expected string after 'package ='")
            end
            pkg_name = adv(st).val
        elseif cur(st).kind == "str" then
            pkg_name = adv(st).val
        elseif match_punct(st, "(") then
            local ts = cur(st)
            if ts.kind ~= "str" then
                perr(st, ts, "expected string inside package(...)")
            end
            pkg_name = adv(st).val
            expect_punct(st, ")")
        else
            perr(st, cur(st), "malformed package declaration")
        end
        match_punct(st, ";")
    else
        perr(st, t0, "fakelua module must start with 'package \"<name>\"'")
    end

    local decls = {}
    local nd = 0

    while cur(st).kind ~= "eof" do
        local t = cur(st)
        if t.kind == "punct" and t.val == ";" then
            adv(st)
        elseif t.kind == "pragma" then
            adv(st)
            local pr = ast.parse_pragma(t.val, filename, t.line)
            if pr.kind == "sys" then
                pending_sys = pr
            elseif pr.kind == "var" then
                pending_var = true
            else
                nprag = nprag + 1
                pragmas[nprag] = pr
            end
        elseif t.kind == "kw" and t.val == "function" then
            adv(st)
            local fname = expect_ident(st)
            local tbl_target = nil
            local is_colon = false
            if match_punct(st, ".") then
                local sub = expect_ident(st)
                if fname == pkg_name then
                    fname = sub
                else
                    tbl_target = fname
                    fname = sub
                end
            elseif match_punct(st, ":") then
                local sub = expect_ident(st)
                tbl_target = fname
                fname = sub
                is_colon = true
            end
            local fn = parse_funcbody(st, t.line)
            if is_colon then
                local new_p = { "self" }
                for pi = 1, #fn.params do new_p[pi + 1] = fn.params[pi] end
                fn.params = new_p
            end
            nd = nd + 1
            if tbl_target then
                if pending_sys then
                    perr(st, t, "--@sys cannot be applied to table method '" .. tbl_target .. "." .. fname .. "'")
                end
                decls[nd] = {
                    tag = "TopTableFunc",
                    tbl_name = tbl_target,
                    field = fname,
                    fn = fn,
                    line = t.line,
                }
            else
                decls[nd] = {
                    tag = "TopFunc",
                    is_local = false,
                    name = fname,
                    fn = fn,
                    sys_sig = pending_sys,
                    line = t.line,
                }
            end
            pending_sys = nil
            pending_var = false
        elseif t.kind == "kw" and t.val == "local" then
            adv(st)
            if match_kw(st, "function") then
                local fname = expect_ident(st)
                local fn = parse_funcbody(st, t.line)
                nd = nd + 1
                decls[nd] = {
                    tag = "TopFunc",
                    is_local = true,
                    name = fname,
                    fn = fn,
                    sys_sig = pending_sys,
                    line = t.line,
                }
                pending_sys = nil
                pending_var = false
            else
                if pending_sys then
                    perr(st, t, "--@sys pragma can only precede a function definition")
                end
                local names = parse_namelist(st)
                local rhs = {}
                if match_punct(st, "=") then
                    rhs = parse_explist(st)
                end
                nd = nd + 1
                decls[nd] = {
                    tag = "TopVars",
                    names = names,
                    rhs = rhs,
                    is_mutable = pending_var,
                    line = t.line,
                }
                pending_var = false
            end
        else
            perr(st, t, "file-level executable statements are forbidden in fakelua (only package, local, and function declarations allowed)")
        end
    end

    if pending_sys then
        perr(st, cur(st), "dangling --@sys pragma at end of file")
    end

    return {
        tag = "Chunk",
        pkg = pkg_name,
        filename = filename,
        pragmas = pragmas,
        decls = decls,
    }
end
