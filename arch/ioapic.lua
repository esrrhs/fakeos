-- ============================================================================
-- arch/ioapic.lua - x86-64 I/O APIC MMIO Driver (Fakelua --mode=kernel)
--
-- Maps the legacy PC I/O APIC (phys 0xFEC00000) into the higher-half kernel
-- address space beside the LAPIC window and routes ISA/PCI IRQs to LAPIC IDs.
-- ============================================================================
package "ioapic"

--@extern tlb_flush() -> void
--@extern lapic_get_id() -> u32
--@extern kprintf(cstr, ...) -> void

local KERNEL_VMA_BASE   = 0xFFFFFFFF80000000
local IOAPIC_VIRT       = 0xFFFFFFFF90200000
local IOAPIC_PHYS       = 0x00000000FEC00000

local IOAPIC_PD_INDEX   = 129 -- next 2 MiB slot after LAPIC (128)
local IOAPIC_REGSEL     = 0x00
local IOAPIC_WIN        = 0x10

local IOAPIC_VER        = 0x01
local IOAPIC_REDTBL     = 0x10

local IOAPIC_MASK       = 0x00010000
local IOAPIC_DEST_SHIFT = 24

local IOAPIC_PT         = mem.bss(4096, 4096)

--@var
local ioapic_regs      = 0
--@var
local ioapic_max_redir = 0

--@sys (u32) -> u32
local function ioapic_read(reg)
    mem.vw32(ioapic_regs + IOAPIC_REGSEL, reg)
    return mem.vr32(ioapic_regs + IOAPIC_WIN)
end

--@sys (u32, u32) -> void
local function ioapic_write(reg, val)
    mem.vw32(ioapic_regs + IOAPIC_REGSEL, reg)
    mem.vw32(ioapic_regs + IOAPIC_WIN, val)
end

--@sys ioapic_init() -> void
function ioapic_init()
    local phys_pt = IOAPIC_PT
    -- Present | RW | PWT | PCD (0x1F)
    mem.w64(phys_pt, IOAPIC_PHYS | 0x1F)

    local pd = hal.sym("boot_pd")
    mem.w64(pd + IOAPIC_PD_INDEX * 8, (phys_pt - KERNEL_VMA_BASE) | 0x03)
    tlb_flush()

    ioapic_regs = IOAPIC_VIRT
    local ver = ioapic_read(IOAPIC_VER)
    ioapic_max_redir = (ver >> 16) & 0xFF

    -- Mask every redirection entry before enabling any device line.
    local i = 0
    while i <= ioapic_max_redir do
        ioapic_write(IOAPIC_REDTBL + 2 * i, IOAPIC_MASK | 0xFF)
        ioapic_write(IOAPIC_REDTBL + 2 * i + 1, 0)
        i = i + 1
    end

    kprintf("[INT] I/O APIC mapped at %p (phys %p), %u redirection entries\n",
            IOAPIC_VIRT, IOAPIC_PHYS, ioapic_max_redir + 1)
end

-- Route ISA IRQ `irq` to IDT vector `vector` targeting this CPU's LAPIC.
-- Edge-triggered, active-high, fixed delivery, physical destination.
--@sys ioapic_route_irq(u32, u32) -> void
function ioapic_route_irq(irq, vector)
    if ioapic_regs == 0 or irq > ioapic_max_redir or vector < 32 or vector > 255 then
        return
    end
    local dest = lapic_get_id()
    local high = dest << IOAPIC_DEST_SHIFT
    local low = vector & 0xFF -- unmasked, edge, active-high
    -- Program destination first, then unmask with the vector.
    ioapic_write(IOAPIC_REDTBL + 2 * irq + 1, high)
    ioapic_write(IOAPIC_REDTBL + 2 * irq, low)
end

--@sys ioapic_mask_irq(u32) -> void
function ioapic_mask_irq(irq)
    if ioapic_regs == 0 or irq > ioapic_max_redir then
        return
    end
    local low = ioapic_read(IOAPIC_REDTBL + 2 * irq)
    ioapic_write(IOAPIC_REDTBL + 2 * irq, low | IOAPIC_MASK)
end

-- PCI INTx: level-triggered, active-low (IOAPIC bits 15 and 13).
--@sys ioapic_route_irq_level(u32, u32) -> void
function ioapic_route_irq_level(irq, vector)
    if ioapic_regs == 0 or irq > ioapic_max_redir or vector < 32 or vector > 255 then
        return
    end
    local dest = lapic_get_id()
    local high = dest << IOAPIC_DEST_SHIFT
    local low = (vector & 0xFF) | (1 << 13) | (1 << 15) -- active-low + level
    ioapic_write(IOAPIC_REDTBL + 2 * irq + 1, high)
    ioapic_write(IOAPIC_REDTBL + 2 * irq, low)
end
