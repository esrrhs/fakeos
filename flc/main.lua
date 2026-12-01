package "main"

local function usage()
    io.ewrite("usage:\n")
    io.ewrite("  flc --scan <in1.lua> [<in2.lua> ...] -o <out.flsig>\n")
    io.ewrite("  flc [--mode=kernel|user] [--c-pkg=<pkg>] [--entry] [--init-pkgs=p1,p2]\n")
    io.ewrite("      [-I <sigs.flsig>]... -c <in.lua> -o <out.c>\n")
end

local function split_csv(s)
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

local function starts_with(s, pfx)
    local plen = #pfx
    return #s >= plen and string.sub(s, 1, plen) == pfx
end

function main()
    local argv = os.args()
    local n = #argv
    if n == 0 then
        usage()
        return 1
    end

    local do_scan = false
    local mode = "user"
    local c_pkg = nil
    local is_entry = false
    local init_pkgs = {}
    local sig_files = {}
    local nsig = 0
    local inputs = {}
    local nin = 0
    local out_path = nil

    local i = 1
    while i <= n do
        local a = argv[i]
        if a == "--scan" then
            do_scan = true
            i = i + 1
        elseif a == "--entry" then
            is_entry = true
            i = i + 1
        elseif starts_with(a, "--mode=") then
            mode = string.sub(a, 8, #a)
            i = i + 1
        elseif starts_with(a, "--c-pkg=") then
            c_pkg = string.sub(a, 9, #a)
            i = i + 1
        elseif starts_with(a, "--init-pkgs=") then
            init_pkgs = split_csv(string.sub(a, 13, #a))
            i = i + 1
        elseif a == "-I" then
            i = i + 1
            if i > n then
                io.ewrite("flc: missing file after -I\n")
                return 1
            end
            nsig = nsig + 1
            sig_files[nsig] = argv[i]
            i = i + 1
        elseif a == "-c" then
            i = i + 1
            if i <= n and not starts_with(argv[i], "-") then
                nin = nin + 1
                inputs[nin] = argv[i]
                i = i + 1
            end
        elseif a == "-o" then
            i = i + 1
            if i > n then
                io.ewrite("flc: missing path after -o\n")
                return 1
            end
            out_path = argv[i]
            i = i + 1
        elseif starts_with(a, "-") then
            io.ewrite("flc: unknown option '" .. a .. "'\n")
            return 1
        else
            nin = nin + 1
            inputs[nin] = a
            i = i + 1
        end
    end

    if nin == 0 or not out_path then
        usage()
        return 1
    end

    local reg = sema.new_sig_registry()
    for si = 1, nsig do
        local stxt = io.read_file(sig_files[si])
        if not stxt then
            io.ewrite("flc: cannot read signature file '" .. sig_files[si] .. "'\n")
            return 1
        end
        sema.load_sigs_text(stxt, reg)
    end

    if do_scan then
        for ii = 1, nin do
            local mark = flrt.mark()
            local path = inputs[ii]
            local src = io.read_file(path)
            if not src then
                io.ewrite("flc: cannot open '" .. path .. "'\n")
                return 1
            end
            local ok, err = pcall(function()
                local toks = tok.tokenize(src, path)
                local chunk = parser.parse_chunk(toks, path)
                sema.collect_chunk_exports(chunk, reg)
            end)
            if not ok then
                io.ewrite("flc: " .. tostring(err) .. "\n")
                return 1
            end
            -- Note: `reg` holds exported metadata strings; keep arena intact across scan
            -- (scan inputs are small) or release only after serializing.
            local _ = mark
        end
        local sig_out = sema.serialize_sigs(reg)
        if not io.write_file(out_path, sig_out) then
            io.ewrite("flc: cannot write '" .. out_path .. "'\n")
            return 1
        end
        return 0
    end

    if nin ~= 1 then
        io.ewrite("flc: -c expects exactly 1 input .lua file\n")
        return 1
    end

    local in_file = inputs[1]
    local src = io.read_file(in_file)
    if not src then
        io.ewrite("flc: cannot open '" .. in_file .. "'\n")
        return 1
    end

    local c_code = nil
    local ok, err = pcall(function()
        local toks = tok.tokenize(src, in_file)
        local chunk = parser.parse_chunk(toks, in_file)
        local sctx = sema.analyze(chunk, reg, mode)
        c_code = cgen.generate(chunk, sctx, {
            mode = mode,
            c_pkg = c_pkg or ("flm_" .. chunk.pkg),
            is_entry = is_entry,
            init_pkgs = init_pkgs,
        })
    end)
    if not ok then
        io.ewrite("flc: " .. tostring(err) .. "\n")
        return 1
    end

    if not io.write_file(out_path, c_code) then
        io.ewrite("flc: cannot write '" .. out_path .. "'\n")
        return 1
    end
    return 0
end
