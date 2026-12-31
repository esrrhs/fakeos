package kernel;
import arch;
import drivers;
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
extern u64 tsc_read(void);
extern u64 sched_clock_ticks(void);
extern u64 sched_current_as_h(void);

/* ---------------------------------------------------------------------------
 * Kernel CSPRNG entropy pool (ChaCha20 RFC 8439 + fast key erasure).
 *
 * Layered entropy sources:
 *   1. PCI VirtIO-RNG (vendor 0x1AF4, device 0x1005 legacy/transitional I/O BAR0)
 *   2. CPU RDRAND (CPUID leaf 1 ECX bit 30)
 *   3. Always-available fallback: CMOS RTC epoch + RDTSC jitter + IRQ/timer stir
 *
 * User-space interfaces:
 *   - SYS_getrandom(buf, len, flags) (Linux x86-64 syscall 318)
 *   - /dev/urandom char device (stateless handle FH_URANDOM_BASE | 1)
 * ------------------------------------------------------------------------- */

enum {
    FH_URANDOM_BASE = 0x00800000u,
    URANDOM_FH_VAL  = 0x00800001u,

    GRND_NONBLOCK_F = 0x0001u,
    GRND_RANDOM_F   = 0x0002u,
    GRND_INSECURE_F = 0x0004u,
    GRND_ALL_F      = 0x0007u,

    RNG_EFAULT      = -14,
    RNG_EINVAL      = -22,
    RNG_CHUNK       = 256,
    RNG_MAX_CALL    = 33554432u, /* 32 MiB cap per getrandom call */

    VIRTIO_VENDOR       = 0x1AF4,
    VIRTIO_DEV_RNG_LEG  = 0x1005,
    VIRTIO_IO_HOST_FEAT = 0,
    VIRTIO_IO_GUEST_FEAT= 4,
    VIRTIO_IO_Q_PFN     = 8,
    VIRTIO_IO_Q_NUM     = 12,
    VIRTIO_IO_Q_SEL     = 14,
    VIRTIO_IO_Q_NOTIFY  = 16,
    VIRTIO_IO_STATUS    = 18,
    VIRTIO_STATUS_ACK   = 1,
    VIRTIO_STATUS_DRV   = 2,
    VIRTIO_STATUS_OK    = 4,
    VRING_DESC_F_WRITE  = 2
};

/* CPUID leaf 1 -> ECX (preserves RBX and RDX for fakecc ABI safety). */
__attribute__((naked)) static u32 rng_cpuid_ecx1(void) {
    /* push rbx; push rdx; mov eax,1; xor ecx,ecx; cpuid; mov eax,ecx; pop rdx; pop rbx; ret */
    __asm__ volatile(".byte 83,82,184,1,0,0,0,49,201,15,162,137,200,90,91,195");
}

/* RDRAND 64-bit -> *out; returns 1 on success (CF=1), 0 on retry needed. */
__attribute__((naked)) static u32 rng_rdrand64(u64 *out) {
    /* rdrand rax; jnc +9; mov [rdi],rax; mov eax,1; ret; xor eax,eax; ret */
    __asm__ volatile(".byte 72,15,199,240,115,9,72,137,7,184,1,0,0,0,195,49,192,195");
}

static volatile u32 rng_lock;
static u32 rng_key[8];
static u32 rng_nonce[3];
static u64 rng_counter;
static u32 rng_seeded;
static u32 rng_has_rdrand;
static u32 rng_has_virtio;
static volatile u64 rng_irq_stir;

/* VirtIO-RNG persistent queue state for optional reseed */
static u16 vrng_io;
static u16 vrng_qsz;
static u64 vrng_vq_phys;
static u64 vrng_buf_phys;
static u16 vrng_last_used;
static u16 vrng_avail_idx;

static u32 rotl32(u32 v, u32 n) {
    return (v << n) | (v >> (32u - n));
}

static void chacha_qr(u32 *x, u32 a, u32 b, u32 c, u32 d) {
    x[a] += x[b]; x[d] ^= x[a]; x[d] = rotl32(x[d], 16u);
    x[c] += x[d]; x[b] ^= x[c]; x[b] = rotl32(x[b], 12u);
    x[a] += x[b]; x[d] ^= x[a]; x[d] = rotl32(x[d], 8u);
    x[c] += x[d]; x[b] ^= x[c]; x[b] = rotl32(x[b], 7u);
}

static void chacha20_block(const u32 key[8], const u32 nonce[3], u32 ctr, u32 out[16]) {
    u32 x[16];
    u32 i;
    x[0]  = 0x61707865u; /* "expa" */
    x[1]  = 0x3320646Eu; /* "nd 3" */
    x[2]  = 0x79622D32u; /* "2-by" */
    x[3]  = 0x6B206574u; /* "te k" */
    for (i = 0; i < 8u; i++) x[4u + i] = key[i];
    x[12] = ctr;
    x[13] = nonce[0];
    x[14] = nonce[1];
    x[15] = nonce[2];

    for (i = 0; i < 16u; i++) out[i] = x[i];

    for (i = 0; i < 10u; i++) {
        chacha_qr(x, 0, 4,  8, 12);
        chacha_qr(x, 1, 5,  9, 13);
        chacha_qr(x, 2, 6, 10, 14);
        chacha_qr(x, 3, 7, 11, 15);
        chacha_qr(x, 0, 5, 10, 15);
        chacha_qr(x, 1, 6, 11, 12);
        chacha_qr(x, 2, 7,  8, 13);
        chacha_qr(x, 3, 4,  9, 14);
    }

    for (i = 0; i < 16u; i++) out[i] += x[i];
}

/* Diffuse state via ChaCha20 block (caller holds rng_lock). */
static void rng_stir_locked(void) {
    u32 blk[16];
    u32 i;
    rng_counter++;
    chacha20_block(rng_key, rng_nonce, (u32)(rng_counter & 0xFFFFFFFFu), blk);
    for (i = 0; i < 8u; i++)  rng_key[i]   ^= blk[i];
    for (i = 0; i < 3u; i++)  rng_nonce[i] ^= blk[8u + i];
    rng_counter ^= ((u64)blk[12] << 32) | (u64)blk[13];
}

static void rng_mix_u64_locked(u64 v) {
    u32 lo = (u32)(v & 0xFFFFFFFFu);
    u32 hi = (u32)(v >> 32);
    u32 idx = (u32)(rng_counter & 7u);
    rng_key[idx] ^= lo;
    rng_key[(idx + 3u) & 7u] ^= hi;
    rng_nonce[idx % 3u] ^= (lo ^ rotl32(hi, 13u));
    rng_stir_locked();
}

static void rng_mix_bytes_locked(const u8 *buf, u32 len) {
    u32 i = 0;
    while (i < len) {
        u64 w = 0;
        u32 j;
        for (j = 0; j < 8u && i < len; j++, i++) {
            w |= ((u64)buf[i]) << (j * 8u);
        }
        rng_mix_u64_locked(w);
    }
}

/* Cheap lock-free IRQ/timer entropy stir. */
void random_add_irq_entropy(u64 sample) {
    u64 cur = rng_irq_stir;
    cur = ((cur << 13) | (cur >> 51)) ^ sample ^ 0x9E3779B97F4A7C15ULL;
    rng_irq_stir = cur;
}

static u64 rng_hhdm_base(void) {
    return 0xFFFF800000000000ULL;
}

static u32 virtio_rng_pull(u8 *out, u32 want) {
    u64 vq_va;
    u64 buf_va;
    u64 avail_off;
    u64 used_off;
    volatile u64 *desc_addr;
    volatile u32 *desc_len;
    volatile u16 *desc_flags;
    volatile u16 *desc_next;
    volatile u16 *avail_idx_p;
    volatile u16 *avail_ring_p;
    volatile u16 *used_idx_p;
    u32 tries;
    u32 i;
    u16 slot;

    if (!rng_has_virtio || vrng_io == 0 || vrng_vq_phys == 0 || vrng_buf_phys == 0) {
        return 0;
    }
    if (want > 64u) want = 64u;
    vq_va = rng_hhdm_base() + vrng_vq_phys;
    buf_va = rng_hhdm_base() + vrng_buf_phys;
    avail_off = (u64)vrng_qsz * 16ULL;
    used_off = (avail_off + 6ULL + (u64)vrng_qsz * 2ULL + 4095ULL) & ~4095ULL;

    slot = 0;
    desc_addr  = (volatile u64 *)(vq_va + (u64)slot * 16ULL + 0ULL);
    desc_len   = (volatile u32 *)(vq_va + (u64)slot * 16ULL + 8ULL);
    desc_flags = (volatile u16 *)(vq_va + (u64)slot * 16ULL + 12ULL);
    desc_next  = (volatile u16 *)(vq_va + (u64)slot * 16ULL + 14ULL);

    *desc_addr  = vrng_buf_phys;
    *desc_len   = want;
    *desc_flags = (u16)VRING_DESC_F_WRITE;
    *desc_next  = 0;

    avail_idx_p  = (volatile u16 *)(vq_va + avail_off + 2ULL);
    avail_ring_p = (volatile u16 *)(vq_va + avail_off + 4ULL);
    used_idx_p   = (volatile u16 *)(vq_va + used_off + 2ULL);

    avail_ring_p[vrng_avail_idx % vrng_qsz] = slot;
    vrng_avail_idx++;
    *avail_idx_p = vrng_avail_idx;

    arch.outw((u16)(vrng_io + VIRTIO_IO_Q_NOTIFY), 0);

    for (tries = 0; tries < 200000u; tries++) {
        if (*used_idx_p != vrng_last_used) {
            vrng_last_used = *used_idx_p;
            for (i = 0; i < want; i++) {
                out[i] = ((volatile u8 *)buf_va)[i];
            }
            return want;
        }
        arch.cpu_pause();
    }
    return 0;
}

static u32 virtio_rng_probe(u8 *seed_out, u32 want) {
    u8 slot;
    u8 func;
    for (slot = 0; slot < 32u; slot++) {
        for (func = 0; func < 8u; func++) {
            u16 ven = drivers.pci_read16(0, slot, func, 0x00);
            u16 dev;
            u32 bar_addr = 0;
            u32 is_io = 0;
            u16 qsz;
            u64 vq_phys;
            u64 buf_phys;
            u32 i;
            if (ven == 0xFFFFu) {
                if (func == 0) break;
                continue;
            }
            dev = drivers.pci_read16(0, slot, func, 0x02);
            if (ven != VIRTIO_VENDOR || dev != VIRTIO_DEV_RNG_LEG) {
                if (func == 0 && (drivers.pci_read8(0, slot, 0, 0x0E) & 0x80u) == 0) {
                    break;
                }
                continue;
            }
            if (!drivers.pci_bar(0, slot, func, 0, &bar_addr, &is_io) || !is_io) {
                continue;
            }
            drivers.pci_enable_busmaster(0, slot, func);
            arch.outb((u16)(bar_addr + VIRTIO_IO_STATUS), 0);
            arch.outb((u16)(bar_addr + VIRTIO_IO_STATUS),
                      (u8)(VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRV));
            arch.outl((u16)(bar_addr + VIRTIO_IO_GUEST_FEAT), 0);
            arch.outw((u16)(bar_addr + VIRTIO_IO_Q_SEL), 0);
            qsz = arch.inw((u16)(bar_addr + VIRTIO_IO_Q_NUM));
            if (qsz < 2u || qsz > 1024u) {
                continue;
            }
            /* Order-3 (32 KiB) covers desc+avail+used up to qsz=1024. */
            vq_phys = mem.pmm_alloc_pages(3);
            buf_phys = mem.pmm_alloc_pages(0);
            if (vq_phys == 0 || buf_phys == 0) {
                continue;
            }
            for (i = 0; i < 32768u; i++) {
                ((volatile u8 *)(rng_hhdm_base() + vq_phys))[i] = 0;
            }
            for (i = 0; i < 4096u; i++) {
                ((volatile u8 *)(rng_hhdm_base() + buf_phys))[i] = 0;
            }
            arch.outl((u16)(bar_addr + VIRTIO_IO_Q_PFN), (u32)(vq_phys >> 12));
            arch.outb((u16)(bar_addr + VIRTIO_IO_STATUS),
                      (u8)(VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRV | VIRTIO_STATUS_OK));

            vrng_io = (u16)bar_addr;
            vrng_qsz = qsz;
            vrng_vq_phys = vq_phys;
            vrng_buf_phys = buf_phys;
            vrng_last_used = 0;
            vrng_avail_idx = 0;
            rng_has_virtio = 1;

            if (virtio_rng_pull(seed_out, want) == want) {
                kprintf("[RNG] VirtIO-RNG PCI 0:%u.%u io=0x%x qsz=%u seeded %uB\n",
                        (u64)slot, (u64)func, (u64)bar_addr, (u64)qsz, (u64)want);
                return want;
            }
            return 0;
        }
    }
    return 0;
}

void random_init(void) {
    u64 flags;
    u8 vbuf[64];
    u32 vgot = 0;
    u32 rdrand_words = 0;
    u32 i;
    u32 ecx1;

    /* Initial fixed domain-separation constants */
    rng_key[0] = 0x243F6A88u; rng_key[1] = 0x85A308D3u;
    rng_key[2] = 0x13198A2Eu; rng_key[3] = 0x03707344u;
    rng_key[4] = 0xA4093822u; rng_key[5] = 0x299F31D0u;
    rng_key[6] = 0x082EFA98u; rng_key[7] = 0xEC4E6C89u;
    rng_nonce[0] = 0x452821E6u;
    rng_nonce[1] = 0x38D01377u;
    rng_nonce[2] = 0xBE5466CFu;
    rng_counter = 1;

    /* 1. Try PCI VirtIO-RNG */
    vgot = virtio_rng_pull(vbuf, 64u);
    if (vgot == 0) {
        vgot = virtio_rng_probe(vbuf, 64u);
    }

    flags = cpu_irq_save();
    spin_lock(&rng_lock);

    if (vgot > 0) {
        rng_mix_bytes_locked(vbuf, vgot);
    }

    /* 2. Try CPU RDRAND (CPUID.01H:ECX[30]) */
    ecx1 = rng_cpuid_ecx1();
    if ((ecx1 & (1u << 30)) != 0) {
        rng_has_rdrand = 1;
        for (i = 0; i < 8u; i++) {
            u32 t;
            u64 w = 0;
            for (t = 0; t < 16u; t++) {
                if (rng_rdrand64(&w)) {
                    rng_mix_u64_locked(w);
                    rdrand_words++;
                    break;
                }
            }
        }
    }

    /* 3. Always mix CMOS RTC wall clock + RDTSC jitter + boot ticks */
    rng_mix_u64_locked(drivers.rtc_boot_epoch());
    rng_mix_u64_locked(drivers.rtc_boot_mono_ns());
    rng_mix_u64_locked(sched_clock_ticks());
    {
        u64 prev = tsc_read();
        for (i = 0; i < 64u; i++) {
            u64 now;
            arch.io_wait();
            now = tsc_read();
            rng_mix_u64_locked(now ^ ((now - prev) << 17) ^ ((u64)i * 0x9E3779B97F4A7C15ULL));
            prev = now;
        }
    }
    rng_mix_u64_locked(rng_irq_stir);
    rng_seeded = 1;

    spin_unlock(&rng_lock);
    cpu_irq_restore(flags);

    kprintf("[RNG] ChaCha20 pool ready (virtio_rng=%s, rdrand=%s/%u, rtc+tsc=yes)\n",
            vgot > 0 ? "yes" : "no",
            rng_has_rdrand ? "yes" : "no",
            (u64)rdrand_words);
}

/* Fill out[0..len-1] with CSPRNG bytes (SMP-safe, fast key erasure). */
void random_bytes(u8 *out, u64 len) {
    u64 flags;
    u64 pos = 0;
    u32 blk[16];
    u32 i;

    if (out == 0 || len == 0) {
        return;
    }

    flags = cpu_irq_save();
    spin_lock(&rng_lock);

    /* Fold latest TSC + IRQ stir + RDRAND word (if available) before extraction. */
    rng_key[0] ^= (u32)(tsc_read() & 0xFFFFFFFFu);
    rng_key[1] ^= (u32)(rng_irq_stir & 0xFFFFFFFFu);
    rng_key[2] ^= (u32)(rng_irq_stir >> 32);
    if (rng_has_rdrand) {
        u64 rw = 0;
        if (rng_rdrand64(&rw)) {
            rng_key[3] ^= (u32)(rw & 0xFFFFFFFFu);
            rng_key[4] ^= (u32)(rw >> 32);
        }
    }

    while (pos < len) {
        u32 take;
        rng_counter++;
        chacha20_block(rng_key, rng_nonce, (u32)(rng_counter & 0xFFFFFFFFu), blk);
        take = (u32)((len - pos) > 64ULL ? 64ULL : (len - pos));
        for (i = 0; i < take; i++) {
            u32 word = blk[i >> 2];
            out[pos + i] = (u8)((word >> ((i & 3u) * 8u)) & 0xFFu);
        }
        pos += take;
    }

    /* Fast key erasure: replace key+nonce with fresh ChaCha20 block. */
    rng_counter++;
    chacha20_block(rng_key, rng_nonce, (u32)(rng_counter & 0xFFFFFFFFu), blk);
    for (i = 0; i < 8u; i++) rng_key[i] = blk[i];
    for (i = 0; i < 3u; i++) rng_nonce[i] = blk[8u + i];

    spin_unlock(&rng_lock);
    cpu_irq_restore(flags);
}

/* ---- /dev/urandom handle helpers ---- */

u32 urandom_fh_is(u32 fh) {
    return (fh & FH_URANDOM_BASE) != 0 && (fh & 0xFF000000u) == 0;
}

u32 urandom_open(void) {
    return URANDOM_FH_VAL;
}

void urandom_retain(u32 fh) {
    (void)fh;
}

u32 urandom_close(u32 fh) {
    return urandom_fh_is(fh) ? 1u : 0u;
}

u64 urandom_read(u32 fh, char *kbuf, u64 len) {
    if (!urandom_fh_is(fh) || kbuf == 0) {
        return (u64)(-1);
    }
    random_bytes((u8 *)kbuf, len);
    return len;
}

u64 urandom_write(u32 fh, const char *kbuf, u64 len) {
    u64 flags;
    u32 mix_len;
    if (!urandom_fh_is(fh) || kbuf == 0) {
        return (u64)(-1);
    }
    mix_len = (u32)(len > 256ULL ? 256ULL : len);
    flags = cpu_irq_save();
    spin_lock(&rng_lock);
    rng_mix_bytes_locked((const u8 *)kbuf, mix_len);
    spin_unlock(&rng_lock);
    cpu_irq_restore(flags);
    return len;
}

/* ---- SYS_getrandom(buf, buflen, flags) (Linux x86-64 #318) ---- */

u64 sys_getrandom(u64 ubuf, u64 buflen, u64 flags) {
    u64 as = sched_current_as_h();
    u8 kbuf[RNG_CHUNK];
    u64 done = 0;

    if ((flags & ~(u64)GRND_ALL_F) != 0) {
        return (u64)RNG_EINVAL;
    }
    if (buflen == 0) {
        return 0;
    }
    if (buflen > (u64)RNG_MAX_CALL) {
        buflen = (u64)RNG_MAX_CALL;
    }
    if (as == 0 || ubuf == 0 || !mem.as_user_range_ok(as, ubuf, buflen)) {
        return (u64)RNG_EFAULT;
    }

    while (done < buflen) {
        u64 want = buflen - done;
        u64 i;
        volatile u8 *u;
        if (want > (u64)RNG_CHUNK) {
            want = (u64)RNG_CHUNK;
        }
        random_bytes(kbuf, want);
        u = (volatile u8 *)(ubuf + done);
        for (i = 0; i < want; i++) {
            u[i] = kbuf[i];
        }
        done += want;
    }
    return done;
}
