-- ============================================================================
-- drivers/uart.lua - COM1 16550 Serial UART Driver (Fakelua --mode=kernel)
--
-- Standard COM1 (0x03F8). RX path can be polled or IRQ-driven (I/O APIC IRQ4);
-- received bytes land in a 512-byte ring buffer that tty drains.
-- ============================================================================
package "uart"

--@extern outb(u16, u8) -> void
--@extern inb(u16) -> u8
--@extern cpu_irq_save() -> u64
--@extern cpu_irq_restore(u64) -> void
--@extern spin_lock(ptr) -> void
--@extern spin_unlock(ptr) -> void

local COM1          = 0x03F8
local UART_RX_CAP   = 512
local UART_IER_RDA  = 0x01  -- received-data available
local UART_MCR_OUT2 = 0x08  -- AUX2 gates the interrupt line

local UART_RX_BUF   = mem.bss(512, 8)
local UART_RX_LOCK  = mem.bss(8, 8)

--@var
local uart_rx_head     = 0
--@var
local uart_rx_tail     = 0
--@var
local uart_rx_count    = 0
--@var
local uart_irq_enabled = 0
--@var
local uart_irq_count   = 0

--@sys uart_init() -> void
function uart_init()
    outb(COM1 + 1, 0x00) -- IER: interrupts off for now
    outb(COM1 + 3, 0x80) -- DLAB on
    outb(COM1 + 0, 0x01) -- divisor lo: 115200
    outb(COM1 + 1, 0x00) -- divisor hi
    outb(COM1 + 3, 0x03) -- 8N1
    outb(COM1 + 2, 0xC7) -- FIFO on, clear, 14-byte trigger
    outb(COM1 + 4, 0x0B) -- DTR|RTS|OUT2
    uart_rx_head = 0
    uart_rx_tail = 0
    uart_rx_count = 0
    uart_irq_enabled = 0
    uart_irq_count = 0
end

-- Arm received-data interrupts. Safe to call after I/O APIC routes IRQ4.
--@sys uart_enable_rx_irq() -> void
function uart_enable_rx_irq()
    local mcr = inb(COM1 + 4)
    outb(COM1 + 4, bit.u8(mcr | UART_MCR_OUT2))
    outb(COM1 + 1, UART_IER_RDA)
    uart_irq_enabled = 1
end

--@sys (u8) -> void
local function uart_rx_push(c)
    if uart_rx_count >= UART_RX_CAP then
        return -- drop on overrun
    end
    mem.w8(UART_RX_BUF + uart_rx_tail, c)
    uart_rx_tail = uart_rx_tail + 1
    if uart_rx_tail >= UART_RX_CAP then
        uart_rx_tail = 0
    end
    uart_rx_count = uart_rx_count + 1
end

-- Called from isr_dispatch on the COM1 vector with interrupts masked.
--@sys () -> void
local function uart_irq_locked()
    local drained = 0
    -- Drain the FIFO while LSR.DR is set.
    while (inb(COM1 + 5) & 0x01) ~= 0 do
        local c = inb(COM1 + 0) & 0xFF
        uart_rx_push(c)
        drained = drained + 1
    end
    if drained ~= 0 then
        uart_irq_count = uart_irq_count + 1
    end
end

--@sys uart_irq() -> void
function uart_irq()
    local flags = cpu_irq_save()
    spin_lock(UART_RX_LOCK)
    uart_irq_locked()
    spin_unlock(UART_RX_LOCK)
    cpu_irq_restore(flags)
end

--@sys uart_irq_count_total() -> u64
function uart_irq_count_total()
    return uart_irq_count
end

--@sys () -> i32
local function uart_is_transmit_empty()
    if (inb(COM1 + 5) & 0x20) ~= 0 then
        return 1
    end
    return 0
end

--@sys uart_putc(i8) -> void
function uart_putc(c)
    if c == 10 then -- '\n'
        while uart_is_transmit_empty() == 0 do
        end
        outb(COM1, 13) -- '\r'
    end
    while uart_is_transmit_empty() == 0 do
    end
    outb(COM1, bit.u8(c))
end

--@sys uart_puts(cstr) -> void
function uart_puts(s)
    local p = s
    while mem.r8(p) ~= 0 do
        uart_putc(bit.i8(mem.r8(p)))
        p = p + 1
    end
end

-- Non-blocking receive: prefer the IRQ ring, then fall back to LSR polling
-- so early-boot and no-APIC paths keep working.
--@sys () -> i32
local function uart_getc_locked()
    if uart_rx_count > 0 then
        local c = mem.r8(UART_RX_BUF + uart_rx_head)
        uart_rx_head = uart_rx_head + 1
        if uart_rx_head >= UART_RX_CAP then
            uart_rx_head = 0
        end
        uart_rx_count = uart_rx_count - 1
        return c
    end
    if (inb(COM1 + 5) & 0x01) == 0 then
        return -1
    end
    return inb(COM1 + 0) & 0xFF
end

--@sys uart_getc_nonblock() -> i32
function uart_getc_nonblock()
    local flags = cpu_irq_save()
    spin_lock(UART_RX_LOCK)
    local c = uart_getc_locked()
    spin_unlock(UART_RX_LOCK)
    cpu_irq_restore(flags)
    return c
end
