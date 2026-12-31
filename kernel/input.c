package kernel;
import types;

typedef types.uint8_t  u8;
typedef types.uint16_t u16;
typedef types.uint32_t u32;
typedef types.uint64_t u64;
typedef types.int32_t  s32;

/* ---------------------------------------------------------------------------
 * Unified keyboard + PS/2 mouse input event stream (/dev/input).
 *
 * Events are 16-byte little-endian records:
 *   struct input_event {
 *       u64 ts_ns;   // monotonic nanoseconds (tsc_ns)
 *       u16 type;    // 1 = EV_KEY, 2 = EV_REL
 *       u16 code;    // scancode / BTN_LEFT(0x110).. / REL_X(0), REL_Y(1)
 *       s32 value;   // key: 0=up, 1=down; rel: signed delta
 *   };
 *
 * IRQ1 (keyboard) and IRQ12 (PS/2 mouse) call input_push_event() via
 * drivers.kbd_event_hook, which appends to the ring under an IRQ-safe
 * spinlock and wakes both blocking /dev/input readers and select/poll/epoll.
 * ------------------------------------------------------------------------- */

enum {
    INPUT_RING_CAP = 256,
    INPUT_OPEN_MAX = 16,
    INPUT_EV_SIZE  = 16,

    FH_INPUT_BASE  = 0x02000000u,
    O_NONBLOCK_IN  = 0x800,

    IN_EAGAIN      = -11,
    IN_EINVAL      = -22,
    IN_EINTR       = -4,
    IN_PARK_INTR   = 2
};

struct input_ev {
    u64 ts_ns;
    u16 type;
    u16 code;
    s32 value;
};

struct input_handle {
    u32 used;
    u32 refs;
    u32 nonblock;
};

static volatile u32 input_lock;
static struct input_ev input_ring[INPUT_RING_CAP];
static u32 input_head;
static u32 input_tail;
static u32 input_count;
static u32 input_wait_token;
static struct input_handle input_handles[INPUT_OPEN_MAX];

extern void spin_lock(volatile u32 *lock);
extern void spin_unlock(volatile u32 *lock);
extern u64 cpu_irq_save(void);
extern void cpu_irq_restore(u64 flags);
extern u64 tsc_ns(void);
extern void sched_wakeup(u64 chan);
extern void sched_park_prepare(u64 chan);
extern u32 sched_park_commit_unlock_spin(u64 chan, volatile u32 *lock, u32 nonrestartable);
extern void select_kick(void);

void input_init(void) {
    u32 i;
    input_head = 0;
    input_tail = 0;
    input_count = 0;
    for (i = 0; i < INPUT_OPEN_MAX; i++) {
        struct input_handle *h = &input_handles[i];
        h->used = 0;
        h->refs = 0;
        h->nonblock = 0;
    }
}

void input_push_event(u16 type, u16 code, s32 value) {
    u64 flags = cpu_irq_save();
    u64 ts = tsc_ns();
    spin_lock(&input_lock);
    if (input_count >= INPUT_RING_CAP) {
        /* Drop oldest event so fresh input never stalls IRQ handlers. */
        input_tail = (input_tail + 1u) % INPUT_RING_CAP;
        input_count = input_count - 1u;
    }
    {
        struct input_ev *ev = &input_ring[input_head];
        ev->ts_ns = ts;
        ev->type = type;
        ev->code = code;
        ev->value = value;
    }
    input_head = (input_head + 1u) % INPUT_RING_CAP;
    input_count = input_count + 1u;
    spin_unlock(&input_lock);
    cpu_irq_restore(flags);

    sched_wakeup((u64)&input_wait_token);
    select_kick();
}

u32 input_fh_is(u32 fh) {
    return (fh & FH_INPUT_BASE) != 0 && (fh & 0xFC000000u) == 0;
}

static u32 input_fh_slot(u32 fh) {
    return fh & ~FH_INPUT_BASE;
}

u32 input_open(u32 open_flags) {
    u64 flags = cpu_irq_save();
    u32 i;
    spin_lock(&input_lock);
    for (i = 0; i < INPUT_OPEN_MAX; i++) {
        struct input_handle *h = &input_handles[i];
        if (!h->used) {
            h->used = 1;
            h->refs = 1;
            h->nonblock = (open_flags & O_NONBLOCK_IN) != 0 ? 1 : 0;
            spin_unlock(&input_lock);
            cpu_irq_restore(flags);
            return FH_INPUT_BASE | i;
        }
    }
    spin_unlock(&input_lock);
    cpu_irq_restore(flags);
    return 0;
}

u32 input_retain(u32 fh) {
    u32 s;
    u64 flags;
    if (!input_fh_is(fh)) {
        return 0;
    }
    s = input_fh_slot(fh);
    if (s >= INPUT_OPEN_MAX) {
        return 0;
    }
    flags = cpu_irq_save();
    spin_lock(&input_lock);
    {
        struct input_handle *h = &input_handles[s];
        if (h->used) {
            h->refs = h->refs + 1u;
            spin_unlock(&input_lock);
            cpu_irq_restore(flags);
            return 1;
        }
    }
    spin_unlock(&input_lock);
    cpu_irq_restore(flags);
    return 0;
}

u32 input_close(u32 fh) {
    u32 s;
    u64 flags;
    if (!input_fh_is(fh)) {
        return 0;
    }
    s = input_fh_slot(fh);
    if (s >= INPUT_OPEN_MAX) {
        return 0;
    }
    flags = cpu_irq_save();
    spin_lock(&input_lock);
    {
        struct input_handle *h = &input_handles[s];
        if (h->used) {
            if (h->refs > 1u) {
                h->refs = h->refs - 1u;
            } else {
                h->used = 0;
                h->refs = 0;
                h->nonblock = 0;
            }
            spin_unlock(&input_lock);
            cpu_irq_restore(flags);
            return 1;
        }
    }
    spin_unlock(&input_lock);
    cpu_irq_restore(flags);
    return 0;
}

u32 input_can_read(u32 fh) {
    u32 s;
    u32 ready;
    u64 flags;
    if (!input_fh_is(fh)) {
        return 0;
    }
    s = input_fh_slot(fh);
    if (s >= INPUT_OPEN_MAX) {
        return 0;
    }
    flags = cpu_irq_save();
    spin_lock(&input_lock);
    ready = (input_handles[s].used && input_count > 0) ? 1u : 0u;
    spin_unlock(&input_lock);
    cpu_irq_restore(flags);
    return ready;
}

static void encode_ev(char *dst, const struct input_ev *ev) {
    u64 ts = ev->ts_ns;
    u32 v = (u32)ev->value;
    u32 i;
    for (i = 0; i < 8; i++) {
        dst[i] = (char)((ts >> (i * 8u)) & 0xFFULL);
    }
    dst[8] = (char)(ev->type & 0xFFu);
    dst[9] = (char)((ev->type >> 8) & 0xFFu);
    dst[10] = (char)(ev->code & 0xFFu);
    dst[11] = (char)((ev->code >> 8) & 0xFFu);
    dst[12] = (char)(v & 0xFFu);
    dst[13] = (char)((v >> 8) & 0xFFu);
    dst[14] = (char)((v >> 16) & 0xFFu);
    dst[15] = (char)((v >> 24) & 0xFFu);
}

u64 input_read(u32 fh, char *kbuf, u64 len) {
    u32 s;
    u64 max_ev;
    if (!input_fh_is(fh) || len < INPUT_EV_SIZE) {
        return (u64)IN_EINVAL;
    }
    s = input_fh_slot(fh);
    if (s >= INPUT_OPEN_MAX) {
        return (u64)IN_EINVAL;
    }
    max_ev = len / INPUT_EV_SIZE;
    for (;;) {
        u64 flags = cpu_irq_save();
        u32 nb;
        spin_lock(&input_lock);
        if (!input_handles[s].used) {
            spin_unlock(&input_lock);
            cpu_irq_restore(flags);
            return (u64)IN_EINVAL;
        }
        if (input_count > 0) {
            u64 got = 0;
            while (got < max_ev && input_count > 0) {
                struct input_ev ev = input_ring[input_tail];
                input_tail = (input_tail + 1u) % INPUT_RING_CAP;
                input_count = input_count - 1u;
                encode_ev(kbuf + got * INPUT_EV_SIZE, &ev);
                got = got + 1u;
            }
            spin_unlock(&input_lock);
            cpu_irq_restore(flags);
            return got * INPUT_EV_SIZE;
        }
        nb = input_handles[s].nonblock;
        if (nb) {
            spin_unlock(&input_lock);
            cpu_irq_restore(flags);
            return (u64)IN_EAGAIN;
        }
        sched_park_prepare((u64)&input_wait_token);
        {
            u32 rc = sched_park_commit_unlock_spin((u64)&input_wait_token, &input_lock, 0);
            cpu_irq_restore(flags);
            if (rc == IN_PARK_INTR) {
                return (u64)IN_EINTR;
            }
        }
    }
}

/* Allow userspace (e.g. headless E2E tests or virtual input bridges) to inject
 * 16-byte input_event records through the same ring + epoll wakeup path. */
u64 input_write(u32 fh, const char *kbuf, u64 len) {
    u64 n;
    u64 i;
    if (!input_fh_is(fh) || len < INPUT_EV_SIZE) {
        return (u64)IN_EINVAL;
    }
    n = len / INPUT_EV_SIZE;
    for (i = 0; i < n; i++) {
        const u8 *p = (const u8 *)(kbuf + i * INPUT_EV_SIZE);
        u16 type = (u16)(((u16)p[8]) | (((u16)p[9]) << 8));
        u16 code = (u16)(((u16)p[10]) | (((u16)p[11]) << 8));
        u32 v = ((u32)p[12])
              | (((u32)p[13]) << 8)
              | (((u32)p[14]) << 16)
              | (((u32)p[15]) << 24);
        input_push_event(type, code, (s32)v);
    }
    return n * INPUT_EV_SIZE;
}
