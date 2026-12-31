-- ============================================================================
-- drivers/vga.lua - VGA 80x25 Text Framebuffer + ANSI CSI Parser (--mode=kernel)
-- ============================================================================
package "vga"

--@extern outb(u16, u8) -> void

local VGA_WIDTH   = 80
local VGA_HEIGHT  = 25
local VGA_BUFFER  = 0xFFFFFFFF800B8000 -- Higher-half VA for physical 0xB8000

local ANSI_NORMAL = 0
local ANSI_ESC    = 1
local ANSI_CSI    = 2

--@var
local cursor_col    = 0
--@var
local cursor_row    = 0
--@var
local current_color = 0x0F -- White on black

--@var
local ansi_state = 0
--@var
local ansi_n0    = 0
--@var
local ansi_n1    = 0
--@var
local ansi_ni    = 0
--@var
local ansi_val   = 0
--@var
local ansi_has   = 0

--@sys () -> void
local function update_hardware_cursor()
    local pos = cursor_row * VGA_WIDTH + cursor_col
    -- High cursor byte (0x0E)
    outb(0x03D4, 0x0E)
    outb(0x03D5, bit.u8((pos >> 8) & 0xFF))
    -- Low cursor byte (0x0F)
    outb(0x03D4, 0x0F)
    outb(0x03D5, bit.u8(pos & 0xFF))
end

--@sys vga_set_color(u8, u8) -> void
function vga_set_color(fg, bg)
    current_color = bit.u8((bg << 4) | (fg & 0x0F))
end

--@sys vga_clear() -> void
function vga_clear()
    local blank = bit.u16(32 | (current_color << 8))
    local total = VGA_WIDTH * VGA_HEIGHT
    local i = 0
    while i < total do
        mem.vw16(VGA_BUFFER + i * 2, blank)
        i = i + 1
    end
    cursor_col = 0
    cursor_row = 0
    update_hardware_cursor()
end

--@sys vga_init() -> void
function vga_init()
    current_color = 0x0F
    vga_clear()
end

--@sys () -> void
local function vga_scroll()
    local blank = bit.u16(32 | (current_color << 8))
    local y = 0
    while y < VGA_HEIGHT - 1 do
        local x = 0
        while x < VGA_WIDTH do
            local src = VGA_BUFFER + ((y + 1) * VGA_WIDTH + x) * 2
            local dst = VGA_BUFFER + (y * VGA_WIDTH + x) * 2
            mem.vw16(dst, mem.vr16(src))
            x = x + 1
        end
        y = y + 1
    end
    local x = 0
    while x < VGA_WIDTH do
        local dst = VGA_BUFFER + ((VGA_HEIGHT - 1) * VGA_WIDTH + x) * 2
        mem.vw16(dst, blank)
        x = x + 1
    end
    cursor_row = VGA_HEIGHT - 1
end

--@sys vga_putc(i8) -> void
function vga_putc(c)
    if c == 10 then -- '\n'
        cursor_col = 0
        cursor_row = cursor_row + 1
    elseif c == 8 then -- '\b'
        if cursor_col > 0 then
            cursor_col = cursor_col - 1
        elseif cursor_row > 0 then
            cursor_row = cursor_row - 1
            cursor_col = VGA_WIDTH - 1
        end
        local blank = bit.u16(32 | (current_color << 8))
        mem.vw16(VGA_BUFFER + (cursor_row * VGA_WIDTH + cursor_col) * 2, blank)
    elseif c == 13 then -- '\r'
        cursor_col = 0
    elseif c == 9 then -- '\t'
        cursor_col = (cursor_col + 4) & (~3)
        if cursor_col >= VGA_WIDTH then
            cursor_col = 0
            cursor_row = cursor_row + 1
        end
    elseif c >= 32 then -- ' '
        local entry = bit.u16(bit.u8(c) | (current_color << 8))
        mem.vw16(VGA_BUFFER + (cursor_row * VGA_WIDTH + cursor_col) * 2, entry)
        cursor_col = cursor_col + 1
        if cursor_col >= VGA_WIDTH then
            cursor_col = 0
            cursor_row = cursor_row + 1
        end
    end

    if cursor_row >= VGA_HEIGHT then
        vga_scroll()
    end

    update_hardware_cursor()
end

--@sys vga_puts(cstr) -> void
function vga_puts(s)
    local p = s
    while mem.r8(p) ~= 0 do
        vga_putc(bit.i8(mem.r8(p)))
        p = p + 1
    end
end

--@sys () -> void
local function ansi_reset_params()
    ansi_n0 = 0
    ansi_n1 = 0
    ansi_ni = 0
    ansi_val = 0
    ansi_has = 0
end

--@sys (i32) -> void
local function ansi_apply_sgr(p)
    if p == 0 then
        current_color = 0x0F
    elseif p >= 30 and p <= 37 then
        current_color = bit.u8((current_color & 0xF0) | (p - 30))
    elseif p >= 40 and p <= 47 then
        current_color = bit.u8((current_color & 0x0F) | ((p - 40) << 4))
    elseif p >= 90 and p <= 97 then
        current_color = bit.u8((current_color & 0xF0) | (8 + (p - 90)))
    end
end

--@sys (i8) -> void
local function ansi_exec(cmd)
    local a = 0
    if ansi_has ~= 0 or ansi_ni > 0 then
        a = ansi_n0
    end
    local b = 0
    if ansi_ni > 0 then
        b = ansi_n1
    end

    if cmd == 74 then -- 'J'
        if a == 2 or a == 0 then
            vga_clear()
        end
    elseif cmd == 72 or cmd == 102 then -- 'H' or 'f'
        local row = 0
        if a > 0 then row = a - 1 end
        local col = 0
        if b > 0 then col = b - 1 end
        if row < 0 then row = 0 end
        if col < 0 then col = 0 end
        if row >= VGA_HEIGHT then row = VGA_HEIGHT - 1 end
        if col >= VGA_WIDTH then col = VGA_WIDTH - 1 end
        cursor_row = row
        cursor_col = col
        update_hardware_cursor()
    elseif cmd == 75 then -- 'K'
        local blank = bit.u16(32 | (current_color << 8))
        local start_x = cursor_col
        local end_x = VGA_WIDTH
        if a == 1 then
            start_x = 0
            end_x = cursor_col + 1
        end
        if a == 2 then
            start_x = 0
            end_x = VGA_WIDTH
        end
        local x = start_x
        while x < end_x do
            mem.vw16(VGA_BUFFER + (cursor_row * VGA_WIDTH + x) * 2, blank)
            x = x + 1
        end
    elseif cmd == 109 then -- 'm'
        if ansi_has == 0 and ansi_ni == 0 then
            ansi_apply_sgr(0)
        else
            ansi_apply_sgr(ansi_n0)
            if ansi_ni > 0 then
                ansi_apply_sgr(ansi_n1)
            end
        end
    elseif cmd == 65 then -- 'A'
        local n = 1
        if a > 0 then n = a end
        cursor_row = cursor_row - n
        if cursor_row < 0 then cursor_row = 0 end
        update_hardware_cursor()
    elseif cmd == 66 then -- 'B'
        local n = 1
        if a > 0 then n = a end
        cursor_row = cursor_row + n
        if cursor_row >= VGA_HEIGHT then cursor_row = VGA_HEIGHT - 1 end
        update_hardware_cursor()
    elseif cmd == 67 then -- 'C'
        local n = 1
        if a > 0 then n = a end
        cursor_col = cursor_col + n
        if cursor_col >= VGA_WIDTH then cursor_col = VGA_WIDTH - 1 end
        update_hardware_cursor()
    elseif cmd == 68 then -- 'D'
        local n = 1
        if a > 0 then n = a end
        cursor_col = cursor_col - n
        if cursor_col < 0 then cursor_col = 0 end
        update_hardware_cursor()
    end
end

--@sys vga_ansi_putc(i8) -> void
function vga_ansi_putc(c)
    if ansi_state == ANSI_NORMAL then
        if c == 0x1B then
            ansi_state = ANSI_ESC
            return
        end
        vga_putc(c)
        return
    end
    if ansi_state == ANSI_ESC then
        if c == 91 then -- '['
            ansi_state = ANSI_CSI
            ansi_reset_params()
            return
        end
        ansi_state = ANSI_NORMAL
        vga_putc(c)
        return
    end
    -- CSI
    if c >= 48 and c <= 57 then -- '0'..'9'
        ansi_val = ansi_val * 10 + (c - 48)
        ansi_has = 1
        return
    end
    if c == 59 then -- ';'
        if ansi_ni == 0 then
            if ansi_has ~= 0 then ansi_n0 = ansi_val else ansi_n0 = 0 end
            ansi_ni = 1
        elseif ansi_ni == 1 then
            if ansi_has ~= 0 then ansi_n1 = ansi_val else ansi_n1 = 0 end
            ansi_ni = 2
        end
        ansi_val = 0
        ansi_has = 0
        return
    end
    if ansi_ni == 0 then
        if ansi_has ~= 0 then ansi_n0 = ansi_val else ansi_n0 = 0 end
    elseif ansi_ni == 1 then
        if ansi_has ~= 0 then ansi_n1 = ansi_val else ansi_n1 = 0 end
    end
    ansi_exec(c)
    ansi_state = ANSI_NORMAL
end
