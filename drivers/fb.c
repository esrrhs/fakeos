package drivers;
import arch;
import mem;
import types;

typedef types.uint8_t  u8;
typedef types.uint16_t u16;
typedef types.uint32_t u32;
typedef types.uint64_t u64;
typedef types.int64_t  i64;

extern void kprintf(const char *fmt, ...);
extern void spin_lock(volatile u32 *lock);
extern void spin_unlock(volatile u32 *lock);
extern u64 cpu_irq_save(void);
extern void cpu_irq_restore(u64 flags);
extern u32 pci_find_device(u16 vendor, u16 device, u8 *obus, u8 *oslot, u8 *ofunc);
extern void pci_enable_busmaster(u8 bus, u8 slot, u8 func);
extern u32 pci_bar64(u8 bus, u8 slot, u8 func, u8 index, u64 *addr, u32 *is_io);

/* ---------------------------------------------------------------------------
 * Bochs / QEMU BGA linear framebuffer driver (PCI 1234:1111) + /dev/fb0.
 *
 * Keeps legacy VGA text mode and serial intact at boot: BGA graphics mode is
 * only programmed when userspace issues FBIOSETMODE or activates LFB via
 * /dev/fb0 read/write/mmap.
 * ------------------------------------------------------------------------- */

enum {
    BGA_PCI_VENDOR = 0x1234,
    BGA_PCI_DEVICE = 0x1111,

    VBE_DISPI_IOPORT_INDEX = 0x01CE,
    VBE_DISPI_IOPORT_DATA  = 0x01CF,

    VBE_DISPI_INDEX_ID          = 0,
    VBE_DISPI_INDEX_XRES        = 1,
    VBE_DISPI_INDEX_YRES        = 2,
    VBE_DISPI_INDEX_BPP         = 3,
    VBE_DISPI_INDEX_ENABLE      = 4,
    VBE_DISPI_INDEX_BANK        = 5,
    VBE_DISPI_INDEX_VIRT_WIDTH  = 6,
    VBE_DISPI_INDEX_VIRT_HEIGHT = 7,
    VBE_DISPI_INDEX_X_OFFSET    = 8,
    VBE_DISPI_INDEX_Y_OFFSET    = 9,

    VBE_DISPI_ID0 = 0xB0C0,
    VBE_DISPI_ID5 = 0xB0C5,

    VBE_DISPI_DISABLED    = 0x00,
    VBE_DISPI_ENABLED     = 0x01,
    VBE_DISPI_LFB_ENABLED = 0x40,

    FB_MIN_W   = 64,
    FB_MAX_W   = 1280,
    FB_MIN_H   = 64,
    FB_MAX_H   = 1024,
    FB_DEF_W   = 640,
    FB_DEF_H   = 480,
    FB_DEF_BPP = 32,
    FB_FMT_XRGB8888 = 1,

    FB_OPEN_MAX = 16,
    FH_FB_BASE  = 0x04000000u,

    FBIOGETINFO = 0x4600,
    FBIOSETMODE = 0x4601,

    FB_SEEK_SET = 0,
    FB_SEEK_CUR = 1,
    FB_SEEK_END = 2
};

static const u64 FB_HHDM_BASE = 0xFFFF800000000000ULL;

struct fb_handle {
    u32 used;
    u32 refs;
    u64 off;
};

static volatile u32 fb_lock;
static u32 fb_ok;
static u32 fb_active;
static u16 fb_bga_id;
static u64 fb_phys;
static u64 fb_mapped_bytes;
static u32 fb_width;
static u32 fb_height;
static u32 fb_pitch;
static u32 fb_bpp;
static u64 fb_size;
static struct fb_handle fb_handles[FB_OPEN_MAX];

static void bga_write(u16 idx, u16 val) {
    arch.outw(VBE_DISPI_IOPORT_INDEX, idx);
    arch.outw(VBE_DISPI_IOPORT_DATA, val);
}

static u16 bga_read(u16 idx) {
    arch.outw(VBE_DISPI_IOPORT_INDEX, idx);
    return arch.inw(VBE_DISPI_IOPORT_DATA);
}

static u32 fb_program_mode_locked(u32 w, u32 h, u32 bpp) {
    u64 pitch = (u64)w * (u64)(bpp / 8u);
    u64 sz = pitch * (u64)h;
    u64 map_len = (sz + 0xFFFULL) & ~0xFFFULL;
    if (w < FB_MIN_W || w > FB_MAX_W || h < FB_MIN_H || h > FB_MAX_H) {
        return 0;
    }
    if ((w & 7u) != 0 || bpp != 32u) {
        return 0;
    }
    bga_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
    bga_write(VBE_DISPI_INDEX_XRES, (u16)w);
    bga_write(VBE_DISPI_INDEX_YRES, (u16)h);
    bga_write(VBE_DISPI_INDEX_BPP, (u16)bpp);
    bga_write(VBE_DISPI_INDEX_VIRT_WIDTH, (u16)w);
    bga_write(VBE_DISPI_INDEX_VIRT_HEIGHT, (u16)h);
    bga_write(VBE_DISPI_INDEX_X_OFFSET, 0);
    bga_write(VBE_DISPI_INDEX_Y_OFFSET, 0);
    bga_write(VBE_DISPI_INDEX_ENABLE, (u16)(VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED));

    fb_width = w;
    fb_height = h;
    fb_bpp = bpp;
    fb_pitch = (u32)pitch;
    fb_size = sz;
    fb_active = 1;
    if (map_len > fb_mapped_bytes) {
        if (!mem.vmm_map_mmio(fb_phys, map_len)) {
            return 0;
        }
        fb_mapped_bytes = map_len;
    }
    return 1;
}

static u32 fb_ensure_active_locked(void) {
    if (!fb_ok) {
        return 0;
    }
    if (!fb_active) {
        return fb_program_mode_locked(fb_width, fb_height, fb_bpp);
    }
    return 1;
}

void fb_init(void) {
    u8 bus = 0;
    u8 slot = 0;
    u8 func = 0;
    u64 bar0 = 0;
    u32 is_io = 0;
    u16 id;
    u32 i;

    fb_ok = 0;
    fb_active = 0;
    fb_phys = 0;
    fb_mapped_bytes = 0;
    fb_width = FB_DEF_W;
    fb_height = FB_DEF_H;
    fb_bpp = FB_DEF_BPP;
    fb_pitch = FB_DEF_W * 4u;
    fb_size = (u64)fb_pitch * (u64)fb_height;
    for (i = 0; i < FB_OPEN_MAX; i++) {
        struct fb_handle *h = &fb_handles[i];
        h->used = 0;
        h->refs = 0;
        h->off = 0;
    }

    if (!pci_find_device(BGA_PCI_VENDOR, BGA_PCI_DEVICE, &bus, &slot, &func)) {
        kprintf("[FB] Bochs BGA (1234:1111) not present
");
        return;
    }
    pci_enable_busmaster(bus, slot, func);
    if (!pci_bar64(bus, slot, func, 0, &bar0, &is_io) || is_io != 0 || bar0 == 0) {
        kprintf("[FB] Bochs BGA BAR0 invalid
");
        return;
    }
    id = bga_read(VBE_DISPI_INDEX_ID);
    if (id < VBE_DISPI_ID0 || id > VBE_DISPI_ID5) {
        kprintf("[FB] Bochs BGA unexpected dispi id=0x%x
", (u64)id);
        return;
    }

    fb_bga_id = id;
    fb_phys = bar0;
    fb_ok = 1;
    kprintf("[FB] Bochs BGA %u:%u.%u id=0x%x LFB phys=%p (default %ux%ux%u, text VGA preserved)
",
            (u64)bus, (u64)slot, (u64)func, (u64)id, fb_phys,
            (u64)fb_width, (u64)fb_height, (u64)fb_bpp);
}

u32 fb_is_present(void) {
    return fb_ok;
}

u64 fb_size_bytes(void) {
    return fb_ok ? fb_size : 0;
}

u32 fb_fh_is(u32 fh) {
    return (fh & FH_FB_BASE) != 0 && (fh & 0xF8000000u) == 0;
}

static u32 fb_fh_slot(u32 fh) {
    return fh & ~FH_FB_BASE;
}

u32 fb_open(void) {
    u64 flags;
    u32 i;
    if (!fb_ok) {
        return 0;
    }
    flags = cpu_irq_save();
    spin_lock(&fb_lock);
    for (i = 0; i < FB_OPEN_MAX; i++) {
        struct fb_handle *h = &fb_handles[i];
        if (!h->used) {
            h->used = 1;
            h->refs = 1;
            h->off = 0;
            spin_unlock(&fb_lock);
            cpu_irq_restore(flags);
            return FH_FB_BASE | i;
        }
    }
    spin_unlock(&fb_lock);
    cpu_irq_restore(flags);
    return 0;
}

u32 fb_retain(u32 fh) {
    u32 s;
    u64 flags;
    if (!fb_fh_is(fh)) {
        return 0;
    }
    s = fb_fh_slot(fh);
    if (s >= FB_OPEN_MAX) {
        return 0;
    }
    flags = cpu_irq_save();
    spin_lock(&fb_lock);
    {
        struct fb_handle *h = &fb_handles[s];
        if (h->used) {
            h->refs = h->refs + 1;
            spin_unlock(&fb_lock);
            cpu_irq_restore(flags);
            return 1;
        }
    }
    spin_unlock(&fb_lock);
    cpu_irq_restore(flags);
    return 0;
}

u32 fb_close(u32 fh) {
    u32 s;
    u64 flags;
    if (!fb_fh_is(fh)) {
        return 0;
    }
    s = fb_fh_slot(fh);
    if (s >= FB_OPEN_MAX) {
        return 0;
    }
    flags = cpu_irq_save();
    spin_lock(&fb_lock);
    {
        struct fb_handle *h = &fb_handles[s];
        if (h->used) {
            if (h->refs > 1) {
                h->refs = h->refs - 1;
            } else {
                h->used = 0;
                h->refs = 0;
                h->off = 0;
            }
            spin_unlock(&fb_lock);
            cpu_irq_restore(flags);
            return 1;
        }
    }
    spin_unlock(&fb_lock);
    cpu_irq_restore(flags);
    return 0;
}

u64 fb_lseek(u32 fh, u64 off, u32 whence) {
    u32 s;
    u64 flags;
    i64 base;
    i64 next;
    if (!fb_fh_is(fh)) {
        return (u64)(-1);
    }
    s = fb_fh_slot(fh);
    if (s >= FB_OPEN_MAX) {
        return (u64)(-1);
    }
    flags = cpu_irq_save();
    spin_lock(&fb_lock);
    {
        struct fb_handle *h = &fb_handles[s];
        if (!h->used) {
            spin_unlock(&fb_lock);
            cpu_irq_restore(flags);
            return (u64)(-1);
        }
        if (whence == FB_SEEK_SET) {
            base = 0;
        } else if (whence == FB_SEEK_CUR) {
            base = (i64)h->off;
        } else if (whence == FB_SEEK_END) {
            base = (i64)fb_size;
        } else {
            spin_unlock(&fb_lock);
            cpu_irq_restore(flags);
            return (u64)(-1);
        }
        next = base + (i64)off;
        if (next < 0) {
            spin_unlock(&fb_lock);
            cpu_irq_restore(flags);
            return (u64)(-1);
        }
        h->off = (u64)next;
        spin_unlock(&fb_lock);
        cpu_irq_restore(flags);
        return (u64)next;
    }
}

u64 fb_read(u32 fh, char *kbuf, u64 len) {
    u32 s;
    u64 flags;
    u64 off;
    u64 avail;
    u64 n;
    u64 i;
    volatile u8 *mmio;
    if (!fb_fh_is(fh)) {
        return (u64)(-1);
    }
    s = fb_fh_slot(fh);
    if (s >= FB_OPEN_MAX) {
        return (u64)(-1);
    }
    flags = cpu_irq_save();
    spin_lock(&fb_lock);
    {
        struct fb_handle *h = &fb_handles[s];
        if (!h->used || !fb_ensure_active_locked()) {
            spin_unlock(&fb_lock);
            cpu_irq_restore(flags);
            return (u64)(-1);
        }
        off = h->off;
        if (off >= fb_size) {
            spin_unlock(&fb_lock);
            cpu_irq_restore(flags);
            return 0;
        }
        avail = fb_size - off;
        n = len < avail ? len : avail;
        mmio = (volatile u8 *)(FB_HHDM_BASE + fb_phys + off);
        for (i = 0; i < n; i++) {
            kbuf[i] = (char)mmio[i];
        }
        h->off = off + n;
    }
    spin_unlock(&fb_lock);
    cpu_irq_restore(flags);
    return n;
}

u64 fb_write(u32 fh, const char *kbuf, u64 len) {
    u32 s;
    u64 flags;
    u64 off;
    u64 avail;
    u64 n;
    u64 i;
    volatile u8 *mmio;
    if (!fb_fh_is(fh)) {
        return (u64)(-1);
    }
    s = fb_fh_slot(fh);
    if (s >= FB_OPEN_MAX) {
        return (u64)(-1);
    }
    flags = cpu_irq_save();
    spin_lock(&fb_lock);
    {
        struct fb_handle *h = &fb_handles[s];
        if (!h->used || !fb_ensure_active_locked()) {
            spin_unlock(&fb_lock);
            cpu_irq_restore(flags);
            return (u64)(-1);
        }
        off = h->off;
        if (off >= fb_size) {
            spin_unlock(&fb_lock);
            cpu_irq_restore(flags);
            return 0;
        }
        avail = fb_size - off;
        n = len < avail ? len : avail;
        mmio = (volatile u8 *)(FB_HHDM_BASE + fb_phys + off);
        for (i = 0; i < n; i++) {
            mmio[i] = (u8)kbuf[i];
        }
        h->off = off + n;
    }
    spin_unlock(&fb_lock);
    cpu_irq_restore(flags);
    return n;
}

static void put_u32_le(volatile u8 *p, u32 v) {
    p[0] = (u8)(v & 0xFFu);
    p[1] = (u8)((v >> 8) & 0xFFu);
    p[2] = (u8)((v >> 16) & 0xFFu);
    p[3] = (u8)((v >> 24) & 0xFFu);
}

static void put_u64_le(volatile u8 *p, u64 v) {
    put_u32_le(p, (u32)(v & 0xFFFFFFFFULL));
    put_u32_le(p + 4, (u32)(v >> 32));
}

static u32 get_u32_le(volatile u8 *p) {
    return ((u32)p[0])
         | (((u32)p[1]) << 8)
         | (((u32)p[2]) << 16)
         | (((u32)p[3]) << 24);
}

/* ioctl on /dev/fb0:
 *   FBIOGETINFO (0x4600): writes 32-byte fb_info
 *     [0..3]   u32 width
 *     [4..7]   u32 height
 *     [8..11]  u32 pitch
 *     [12..15] u32 bpp
 *     [16..19] u32 format (1 = XRGB8888)
 *     [20..23] u32 flags  (bit 0 = active)
 *     [24..31] u64 size
 *   FBIOSETMODE (0x4601): reads 12-byte fb_mode_req
 *     [0..3]   u32 width  (64..1280, multiple of 8)
 *     [4..7]   u32 height (64..1024)
 *     [8..11]  u32 bpp    (32)
 */
u64 fb_ioctl(u32 fh, u64 req, u64 arg, u64 as) {
    u64 flags;
    u32 s;
    if (!fb_fh_is(fh) || as == 0) {
        return (u64)(-22);
    }
    s = fb_fh_slot(fh);
    if (s >= FB_OPEN_MAX || !fb_handles[s].used) {
        return (u64)(-9);
    }
    if (req == FBIOGETINFO) {
        u32 w;
        u32 h;
        u32 p;
        u32 bpp;
        u32 act;
        u64 sz;
        volatile u8 *u;
        if (!mem.as_user_range_ok(as, arg, 32)) {
            return (u64)(-14);
        }
        flags = cpu_irq_save();
        spin_lock(&fb_lock);
        w = fb_width;
        h = fb_height;
        p = fb_pitch;
        bpp = fb_bpp;
        act = fb_active;
        sz = fb_size;
        spin_unlock(&fb_lock);
        cpu_irq_restore(flags);
        u = (volatile u8 *)arg;
        put_u32_le(u + 0, w);
        put_u32_le(u + 4, h);
        put_u32_le(u + 8, p);
        put_u32_le(u + 12, bpp);
        put_u32_le(u + 16, FB_FMT_XRGB8888);
        put_u32_le(u + 20, act);
        put_u64_le(u + 24, sz);
        return 0;
    }
    if (req == FBIOSETMODE) {
        volatile u8 *u;
        u32 w;
        u32 h;
        u32 bpp;
        u32 ok;
        if (!mem.as_user_range_ok(as, arg, 12)) {
            return (u64)(-14);
        }
        u = (volatile u8 *)arg;
        w = get_u32_le(u + 0);
        h = get_u32_le(u + 4);
        bpp = get_u32_le(u + 8);
        flags = cpu_irq_save();
        spin_lock(&fb_lock);
        ok = fb_program_mode_locked(w, h, bpp);
        spin_unlock(&fb_lock);
        cpu_irq_restore(flags);
        return ok ? 0 : (u64)(-22);
    }
    return (u64)(-25);
}

u32 fb_mmap_params(u32 fh, u64 off, u64 alen, u64 *phys_out) {
    u64 flags;
    u64 max_len;
    u32 s;
    if (!fb_fh_is(fh) || phys_out == 0 || alen == 0 || (off & 0xFFFULL) != 0) {
        return 0;
    }
    s = fb_fh_slot(fh);
    if (s >= FB_OPEN_MAX) {
        return 0;
    }
    flags = cpu_irq_save();
    spin_lock(&fb_lock);
    if (!fb_handles[s].used || !fb_ensure_active_locked()) {
        spin_unlock(&fb_lock);
        cpu_irq_restore(flags);
        return 0;
    }
    max_len = (fb_size + 0xFFFULL) & ~0xFFFULL;
    if (off >= max_len || alen > max_len - off) {
        spin_unlock(&fb_lock);
        cpu_irq_restore(flags);
        return 0;
    }
    *phys_out = fb_phys + off;
    spin_unlock(&fb_lock);
    cpu_irq_restore(flags);
    return 1;
}
