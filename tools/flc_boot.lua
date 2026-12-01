#!/usr/bin/env lua
-- =============================================================================
-- Stage-0 Bootstrap Runner for `flc` on host Lua 5.4.
--
-- Executes the exact `flc/*.lua` sources unmodified in a clean fakelua-compatible
-- package environment so Stage-0 compiles `flc/*.lua` -> C -> native Stage-1 `flc`.
-- =============================================================================

local script_path = arg[0] or "tools/flc_boot.lua"
local root_dir = script_path:match("^(.*)/tools/flc_boot%.lua$") or "."

local cli_args = {}
cli_args[0] = script_path
for i = 1, #arg do
    cli_args[i] = arg[i]
end

local host_env = {
    tostring = tostring,
    tonumber = tonumber,
    type     = type,
    error    = error,
    assert   = assert,
    pcall    = pcall,
    pairs    = pairs,
    ipairs   = ipairs,
    print    = print,
    string   = string,
    table    = table,
    flrt = {
        mark       = function() return 0 end,
        release    = function(_) end,
        reset      = function() end,
        arena_used = function() return 0 end,
    },
    io = {
        write  = function(s) io.stdout:write(tostring(s)); return true end,
        ewrite = function(s) io.stderr:write(tostring(s)); return true end,
        read_file = function(path)
            local f = io.open(path, "rb")
            if not f then return nil end
            local data = f:read("*a")
            f:close()
            return data
        end,
        write_file = function(path, content)
            local f = io.open(path, "wb")
            if not f then return false end
            local ok = f:write(content)
            f:close()
            return ok ~= nil
        end,
    },
    os = {
        args = function() return cli_args end,
        exit = os.exit,
    },
}

local function load_flc_module(rel_path)
    local full_path = root_dir .. "/" .. rel_path
    local cur_pkg = nil
    local mod_env = setmetatable({}, {
        __index = function(_, k)
            if k == "package" then
                return function(pname)
                    cur_pkg = pname
                    host_env[pname] = host_env[pname] or {}
                end
            end
            if cur_pkg and host_env[cur_pkg] and host_env[cur_pkg][k] ~= nil then
                return host_env[cur_pkg][k]
            end
            return host_env[k]
        end,
        __newindex = function(_, k, v)
            if k == "package" and type(v) == "string" then
                cur_pkg = v
                host_env[v] = host_env[v] or {}
                return
            end
            assert(cur_pkg ~= nil, full_path .. ": global assignment before package header: " .. tostring(k))
            host_env[cur_pkg][k] = v
        end,
    })
    local chunk, err = loadfile(full_path, "t", mod_env)
    if not chunk then
        io.stderr:write("flc_boot load error: " .. tostring(err) .. "\n")
        os.exit(1)
    end
    chunk()
end

local modules = {
    "flc/tok.lua",
    "flc/ast.lua",
    "flc/parser.lua",
    "flc/sema.lua",
    "flc/cgen.lua",
    "flc/main.lua",
}

for _, m in ipairs(modules) do
    load_flc_module(m)
end

local rc = host_env.main.main()
os.exit(rc or 0)
