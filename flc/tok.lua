package "tok"

local KEYWORDS = {
    ["and"]      = true,
    ["break"]    = true,
    ["continue"] = true,
    ["do"]       = true,
    ["else"]     = true,
    ["elseif"]   = true,
    ["end"]      = true,
    ["false"]    = true,
    ["for"]      = true,
    ["function"] = true,
    ["goto"]     = true,
    ["if"]       = true,
    ["in"]       = true,
    ["local"]    = true,
    ["nil"]      = true,
    ["not"]      = true,
    ["or"]       = true,
    ["repeat"]   = true,
    ["return"]   = true,
    ["then"]     = true,
    ["true"]     = true,
    ["until"]    = true,
    ["while"]    = true,
}

local function is_alpha(b)
    return (b >= 65 and b <= 90) or (b >= 97 and b <= 122) or b == 95
end

local function is_digit(b)
    return b >= 48 and b <= 57
end

local function is_alnum(b)
    return is_alpha(b) or is_digit(b)
end

local function hex_val(b)
    if b >= 48 and b <= 57 then
        return b - 48
    elseif b >= 65 and b <= 70 then
        return b - 65 + 10
    elseif b >= 97 and b <= 102 then
        return b - 97 + 10
    end
    return -1
end

local function lex_err(filename, line, col, msg)
    error(filename .. ":" .. tostring(line) .. ":" .. tostring(col) .. ": " .. msg)
end

-- Check if src at pos starts `[=*[` and return count of `=` (or -1 if no match).
local function match_long_open(src, len, pos)
    if pos > len or string.byte(src, pos) ~= 91 then -- '['
        return -1
    end
    local p = pos + 1
    local eqs = 0
    while p <= len and string.byte(src, p) == 61 do -- '='
        eqs = eqs + 1
        p = p + 1
    end
    if p <= len and string.byte(src, p) == 91 then -- '['
        return eqs
    end
    return -1
end

-- Read body of `[=*[ ... ]=*]`; pos points just after opening `[=*[`.
-- Returns (content_str, new_pos, new_line).
local function read_long_bracket(src, len, pos, eqs, filename, start_line, start_col, strip_nl)
    local line = start_line
    if strip_nl and pos <= len then
        local b0 = string.byte(src, pos)
        if b0 == 13 then -- '\r'
            pos = pos + 1
            if pos <= len and string.byte(src, pos) == 10 then
                pos = pos + 1
            end
            line = line + 1
        elseif b0 == 10 then -- '\n'
            pos = pos + 1
            line = line + 1
        end
    end
    local body_start = pos
    while pos <= len do
        local b = string.byte(src, pos)
        if b == 10 then
            line = line + 1
            pos = pos + 1
        elseif b == 93 then -- ']'
            local p = pos + 1
            local k = 0
            while k < eqs and p <= len and string.byte(src, p) == 61 do
                k = k + 1
                p = p + 1
            end
            if k == eqs and p <= len and string.byte(src, p) == 93 then
                local content = ""
                if pos > body_start then
                    content = string.sub(src, body_start, pos - 1)
                end
                return content, p + 1, line
            end
            pos = pos + 1
        else
            pos = pos + 1
        end
    end
    lex_err(filename, start_line, start_col, "unfinished long string or comment")
    return "", pos, line
end

local function read_short_string(src, len, pos, quote_b, filename, line, start_col)
    local parts = {}
    local nparts = 0
    while pos <= len do
        local b = string.byte(src, pos)
        if b == quote_b then
            return table.concat(parts, ""), pos + 1
        elseif b == 10 or b == 13 then
            lex_err(filename, line, start_col, "unfinished short string")
        elseif b == 92 then -- '\\'
            pos = pos + 1
            if pos > len then
                lex_err(filename, line, start_col, "unfinished escape in string")
            end
            local e = string.byte(src, pos)
            local ch = nil
            if e == 110 then ch = "\n"; pos = pos + 1
            elseif e == 114 then ch = "\r"; pos = pos + 1
            elseif e == 116 then ch = "\t"; pos = pos + 1
            elseif e == 92  then ch = "\\"; pos = pos + 1
            elseif e == 39  then ch = "'";  pos = pos + 1
            elseif e == 34  then ch = "\""; pos = pos + 1
            elseif e == 48 and (pos + 1 > len or not is_digit(string.byte(src, pos + 1))) then
                ch = string.char(0)
                pos = pos + 1
            elseif e == 97  then ch = string.char(7);  pos = pos + 1
            elseif e == 98  then ch = string.char(8);  pos = pos + 1
            elseif e == 102 then ch = string.char(12); pos = pos + 1
            elseif e == 118 then ch = string.char(11); pos = pos + 1
            elseif e == 120 then -- \xHH
                if pos + 2 > len then
                    lex_err(filename, line, start_col, "invalid \\x escape")
                end
                local h1 = hex_val(string.byte(src, pos + 1))
                local h2 = hex_val(string.byte(src, pos + 2))
                if h1 < 0 or h2 < 0 then
                    lex_err(filename, line, start_col, "invalid hex digit in \\x escape")
                end
                ch = string.char(h1 * 16 + h2)
                pos = pos + 3
            elseif is_digit(e) then -- \ddd (1..3 decimal digits)
                local v = e - 48
                pos = pos + 1
                local dcnt = 1
                while dcnt < 3 and pos <= len and is_digit(string.byte(src, pos)) do
                    v = v * 10 + (string.byte(src, pos) - 48)
                    pos = pos + 1
                    dcnt = dcnt + 1
                end
                if v > 255 then
                    lex_err(filename, line, start_col, "decimal escape too large")
                end
                ch = string.char(v)
            else
                ch = string.char(e)
                pos = pos + 1
            end
            nparts = nparts + 1
            parts[nparts] = ch
        else
            local run_start = pos
            pos = pos + 1
            while pos <= len do
                local nb = string.byte(src, pos)
                if nb == quote_b or nb == 92 or nb == 10 or nb == 13 then
                    break
                end
                pos = pos + 1
            end
            nparts = nparts + 1
            parts[nparts] = string.sub(src, run_start, pos - 1)
        end
    end
    lex_err(filename, line, start_col, "unfinished short string")
    return "", pos
end

local function parse_u64_wrap(raw, is_hex, filename, line, col)
    local acc = 0
    local n = #raw
    if is_hex then
        local i = 3
        if i > n then
            lex_err(filename, line, col, "malformed hex literal '" .. raw .. "'")
        end
        while i <= n do
            local d = hex_val(string.byte(raw, i))
            if d < 0 then
                lex_err(filename, line, col, "malformed hex literal '" .. raw .. "'")
            end
            acc = (acc << 4) | d
            i = i + 1
        end
    else
        local i = 1
        while i <= n do
            local b = string.byte(raw, i)
            if not is_digit(b) then
                lex_err(filename, line, col, "malformed integer literal '" .. raw .. "'")
            end
            acc = acc * 10 + (b - 48)
            i = i + 1
        end
    end
    return acc
end

local function trim_ws(s)
    local n = #s
    local a = 1
    while a <= n do
        local b = string.byte(s, a)
        if b ~= 32 and b ~= 9 and b ~= 13 then
            break
        end
        a = a + 1
    end
    local z = n
    while z >= a do
        local b = string.byte(s, z)
        if b ~= 32 and b ~= 9 and b ~= 13 then
            break
        end
        z = z - 1
    end
    if a > z then
        return ""
    end
    return string.sub(s, a, z)
end

function tokenize(src, filename)
    local tokens = {}
    local ntok = 0
    local len = #src
    local pos = 1
    local line = 1
    local line_start = 1

    -- Skip UTF-8 BOM or #! shebang on line 1 if present.
    if len >= 3 and string.byte(src, 1) == 239 and string.byte(src, 2) == 187 and string.byte(src, 3) == 191 then
        pos = 4
        line_start = 4
    end
    if pos + 1 <= len and string.byte(src, pos) == 35 and string.byte(src, pos + 1) == 33 then
        while pos <= len and string.byte(src, pos) ~= 10 do
            pos = pos + 1
        end
    end

    while pos <= len do
        local b = string.byte(src, pos)
        local col = pos - line_start + 1

        if b == 32 or b == 9 or b == 11 or b == 12 then
            pos = pos + 1
        elseif b == 13 then
            pos = pos + 1
            if pos <= len and string.byte(src, pos) == 10 then
                pos = pos + 1
            end
            line = line + 1
            line_start = pos
        elseif b == 10 then
            pos = pos + 1
            line = line + 1
            line_start = pos
        elseif b == 45 and pos + 1 <= len and string.byte(src, pos + 1) == 45 then -- '--'
            local c_pos = pos + 2
            local eqs = match_long_open(src, len, c_pos)
            if eqs >= 0 then
                local _, next_pos, next_line = read_long_bracket(
                    src, len, c_pos + eqs + 2, eqs, filename, line, col, false
                )
                pos = next_pos
                if next_line ~= line then
                    line = next_line
                    line_start = pos
                end
            elseif c_pos <= len and string.byte(src, c_pos) == 64 then -- '--@' pragma
                local p_start = c_pos + 1
                while pos <= len and string.byte(src, pos) ~= 10 do
                    pos = pos + 1
                end
                local raw_p = trim_ws(string.sub(src, p_start, pos - 1))
                if #raw_p > 0 then
                    ntok = ntok + 1
                    tokens[ntok] = { kind = "pragma", val = raw_p, line = line, col = col }
                end
            else
                while pos <= len and string.byte(src, pos) ~= 10 do
                    pos = pos + 1
                end
            end
        elseif is_alpha(b) then
            local s_pos = pos
            pos = pos + 1
            while pos <= len and is_alnum(string.byte(src, pos)) do
                pos = pos + 1
            end
            local word = string.sub(src, s_pos, pos - 1)
            if KEYWORDS[word] then
                ntok = ntok + 1
                tokens[ntok] = { kind = "kw", val = word, line = line, col = col }
            else
                ntok = ntok + 1
                tokens[ntok] = { kind = "ident", val = word, line = line, col = col }
            end
        elseif is_digit(b) then
            local s_pos = pos
            local is_hex = false
            local is_flt = false
            if b == 48 and pos + 1 <= len then
                local nx = string.byte(src, pos + 1)
                if nx == 120 or nx == 88 then
                    is_hex = true
                    pos = pos + 2
                    while pos <= len and hex_val(string.byte(src, pos)) >= 0 do
                        pos = pos + 1
                    end
                end
            end
            if not is_hex then
                while pos <= len and is_digit(string.byte(src, pos)) do
                    pos = pos + 1
                end
                if pos <= len and string.byte(src, pos) == 46 then
                    -- Check it's not `..` concat!
                    if not (pos + 1 <= len and string.byte(src, pos + 1) == 46) then
                        is_flt = true
                        pos = pos + 1
                        while pos <= len and is_digit(string.byte(src, pos)) do
                            pos = pos + 1
                        end
                    end
                end
                if pos <= len then
                    local eb = string.byte(src, pos)
                    if eb == 101 or eb == 69 then
                        is_flt = true
                        pos = pos + 1
                        if pos <= len and (string.byte(src, pos) == 43 or string.byte(src, pos) == 45) then
                            pos = pos + 1
                        end
                        while pos <= len and is_digit(string.byte(src, pos)) do
                            pos = pos + 1
                        end
                    end
                end
            end
            local raw = string.sub(src, s_pos, pos - 1)
            if is_flt then
                ntok = ntok + 1
                tokens[ntok] = { kind = "float", val = raw, raw = raw, line = line, col = col }
            else
                local iv = parse_u64_wrap(raw, is_hex, filename, line, col)
                ntok = ntok + 1
                tokens[ntok] = { kind = "int", val = raw, raw = raw, ival = iv, is_hex = is_hex, line = line, col = col }
            end
        elseif b == 34 or b == 39 then -- '"' or "'"
            local s_val, next_pos = read_short_string(src, len, pos + 1, b, filename, line, col)
            pos = next_pos
            ntok = ntok + 1
            tokens[ntok] = { kind = "str", val = s_val, line = line, col = col }
        elseif b == 91 then -- '[' or '[=['
            local eqs = match_long_open(src, len, pos)
            if eqs >= 0 then
                local s_val, next_pos, next_line = read_long_bracket(
                    src, len, pos + eqs + 2, eqs, filename, line, col, true
                )
                ntok = ntok + 1
                tokens[ntok] = { kind = "str", val = s_val, line = line, col = col }
                pos = next_pos
                if next_line ~= line then
                    line = next_line
                    line_start = pos
                end
            else
                pos = pos + 1
                ntok = ntok + 1
                tokens[ntok] = { kind = "punct", val = "[", line = line, col = col }
            end
        else
            local b2 = 0
            if pos + 1 <= len then
                b2 = string.byte(src, pos + 1)
            end
            if b == 61 and b2 == 61 then
                ntok = ntok + 1; tokens[ntok] = { kind = "op", val = "==", line = line, col = col }; pos = pos + 2
            elseif b == 126 and b2 == 61 then
                ntok = ntok + 1; tokens[ntok] = { kind = "op", val = "~=", line = line, col = col }; pos = pos + 2
            elseif b == 60 and b2 == 61 then
                ntok = ntok + 1; tokens[ntok] = { kind = "op", val = "<=", line = line, col = col }; pos = pos + 2
            elseif b == 62 and b2 == 61 then
                ntok = ntok + 1; tokens[ntok] = { kind = "op", val = ">=", line = line, col = col }; pos = pos + 2
            elseif b == 60 and b2 == 60 then
                ntok = ntok + 1; tokens[ntok] = { kind = "op", val = "<<", line = line, col = col }; pos = pos + 2
            elseif b == 62 and b2 == 62 then
                ntok = ntok + 1; tokens[ntok] = { kind = "op", val = ">>", line = line, col = col }; pos = pos + 2
            elseif b == 47 and b2 == 47 then
                ntok = ntok + 1; tokens[ntok] = { kind = "op", val = "//", line = line, col = col }; pos = pos + 2
            elseif b == 58 and b2 == 58 then
                ntok = ntok + 1; tokens[ntok] = { kind = "punct", val = "::", line = line, col = col }; pos = pos + 2
            elseif b == 46 and b2 == 46 then
                if pos + 2 <= len and string.byte(src, pos + 2) == 46 then
                    ntok = ntok + 1; tokens[ntok] = { kind = "punct", val = "...", line = line, col = col }; pos = pos + 3
                else
                    ntok = ntok + 1; tokens[ntok] = { kind = "op", val = "..", line = line, col = col }; pos = pos + 2
                end
            elseif b == 43 or b == 45 or b == 42 or b == 47 or b == 37 or b == 94
                or b == 38 or b == 124 or b == 126 or b == 60 or b == 62 or b == 35 then
                ntok = ntok + 1
                tokens[ntok] = { kind = "op", val = string.char(b), line = line, col = col }
                pos = pos + 1
            elseif b == 61 or b == 40 or b == 41 or b == 123 or b == 125 or b == 93
                or b == 59 or b == 58 or b == 44 or b == 46 then
                ntok = ntok + 1
                tokens[ntok] = { kind = "punct", val = string.char(b), line = line, col = col }
                pos = pos + 1
            else
                lex_err(filename, line, col, "unexpected character byte " .. tostring(b))
            end
        end
    end

    ntok = ntok + 1
    tokens[ntok] = { kind = "eof", val = "<eof>", line = line, col = pos - line_start + 1 }
    return tokens
end
