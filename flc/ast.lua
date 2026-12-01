package "ast"

local C_TYPE_MAP = {
    ["void"] = "void",
    ["i8"]   = "i8",
    ["u8"]   = "u8",
    ["i16"]  = "i16",
    ["u16"]  = "u16",
    ["i32"]  = "i32",
    ["u32"]  = "u32",
    ["i64"]  = "i64",
    ["u64"]  = "u64",
    ["ptr"]  = "void *",
    ["cstr"] = "const char *",
}

function is_valid_ctype(t)
    return C_TYPE_MAP[t] ~= nil
end

function ctype_to_c(t)
    local m = C_TYPE_MAP[t]
    if not m then
        error("unknown bare-metal C type '" .. tostring(t) .. "'")
    end
    return m
end

local function is_ws(b)
    return b == 32 or b == 9 or b == 13
end

local function trim(s)
    local n = #s
    local a = 1
    while a <= n and is_ws(string.byte(s, a)) do a = a + 1 end
    local z = n
    while z >= a and is_ws(string.byte(s, z)) do z = z - 1 end
    if a > z then return "" end
    return string.sub(s, a, z)
end

local function split_words(s)
    local out = {}
    local nout = 0
    local n = #s
    local i = 1
    while i <= n do
        while i <= n and is_ws(string.byte(s, i)) do i = i + 1 end
        if i <= n then
            local j = i
            while j <= n and not is_ws(string.byte(s, j)) do j = j + 1 end
            nout = nout + 1
            out[nout] = string.sub(s, i, j - 1)
            i = j
        end
    end
    return out
end

-- Parse signature `[name](t1, t2, ...) -> ret_t`
local function parse_fn_sig(rest, filename, line, require_name)
    local lp = string.find(rest, "(", 1, true)
    local rp = string.find(rest, ")", 1, true)
    local arrow = string.find(rest, "->", 1, true)
    if not lp or not rp or rp < lp or not arrow or arrow < rp then
        error(filename .. ":" .. tostring(line) .. ": malformed signature '" .. rest .. "'")
    end
    local cname = trim(string.sub(rest, 1, lp - 1))
    if require_name and #cname == 0 then
        error(filename .. ":" .. tostring(line) .. ": missing symbol name in '" .. rest .. "'")
    end
    local pstr = trim(string.sub(rest, lp + 1, rp - 1))
    local ret_t = trim(string.sub(rest, arrow + 2, #rest))
    if not is_valid_ctype(ret_t) then
        error(filename .. ":" .. tostring(line) .. ": invalid return type '" .. ret_t .. "'")
    end

    local ptypes = {}
    local np = 0
    local is_vararg = false
    if #pstr > 0 and pstr ~= "void" then
        local pos = 1
        local plen = #pstr
        while pos <= plen do
            local comma = string.find(pstr, ",", pos, true)
            local item = ""
            if comma then
                item = trim(string.sub(pstr, pos, comma - 1))
                pos = comma + 1
            else
                item = trim(string.sub(pstr, pos, plen))
                pos = plen + 1
            end
            if item == "..." then
                is_vararg = true
            else
                if not is_valid_ctype(item) or item == "void" then
                    error(filename .. ":" .. tostring(line) .. ": invalid param type '" .. item .. "'")
                end
                np = np + 1
                ptypes[np] = item
            end
        end
    end
    return {
        cname = cname,
        ptypes = ptypes,
        ret_t = ret_t,
        is_vararg = is_vararg,
    }
end

-- Supported pragmas:
--   --@sys [export_sym](t1, t2) -> ret_t
--   --@extern c_sym(t1, t2) -> ret_t
--   --@extern_var c_sym type
--   --@export_var c_sym type [= int_lit]
--   --@export_bss c_sym size_bytes
--   --@var
function parse_pragma(raw, filename, line)
    if raw == "var" then
        return { kind = "var", line = line }
    end
    local sp = string.find(raw, " ", 1, true)
    local tab = string.find(raw, "\t", 1, true)
    if tab and (not sp or tab < sp) then sp = tab end
    if not sp then
        error(filename .. ":" .. tostring(line) .. ": unknown pragma '@" .. raw .. "'")
    end
    local head = string.sub(raw, 1, sp - 1)
    local rest = trim(string.sub(raw, sp + 1, #raw))

    if head == "sys" then
        local sig = parse_fn_sig(rest, filename, line, false)
        sig.kind = "sys"
        sig.line = line
        return sig
    elseif head == "extern" then
        local sig = parse_fn_sig(rest, filename, line, true)
        sig.kind = "extern"
        sig.line = line
        return sig
    elseif head == "extern_var" then
        local w = split_words(rest)
        if #w ~= 2 or not is_valid_ctype(w[2]) then
            error(filename .. ":" .. tostring(line) .. ": usage: --@extern_var <sym> <type>")
        end
        return { kind = "extern_var", cname = w[1], vtype = w[2], line = line }
    elseif head == "export_var" then
        local eq = string.find(rest, "=", 1, true)
        local left = rest
        local init_s = "0"
        if eq then
            left = trim(string.sub(rest, 1, eq - 1))
            init_s = trim(string.sub(rest, eq + 1, #rest))
        end
        local w = split_words(left)
        if #w ~= 2 or not is_valid_ctype(w[2]) then
            error(filename .. ":" .. tostring(line) .. ": usage: --@export_var <sym> <type> [= <init>]")
        end
        local iv = tonumber(init_s)
        if not iv then
            error(filename .. ":" .. tostring(line) .. ": invalid integer initializer '" .. init_s .. "'")
        end
        return { kind = "export_var", cname = w[1], vtype = w[2], init_val = iv, line = line }
    elseif head == "export_bss" then
        local w = split_words(rest)
        if #w < 2 then
            error(filename .. ":" .. tostring(line) .. ": usage: --@export_bss <sym> <bytes> [align]")
        end
        local sz = tonumber(w[2])
        local al = 16
        if #w >= 3 then al = tonumber(w[3]) or 16 end
        if not sz or sz <= 0 then
            error(filename .. ":" .. tostring(line) .. ": invalid bss size '" .. w[2] .. "'")
        end
        return { kind = "export_bss", cname = w[1], size = sz, align = al, line = line }
    end

    error(filename .. ":" .. tostring(line) .. ": unknown pragma '@" .. head .. "'")
end
