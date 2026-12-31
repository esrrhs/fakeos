package kernel;
import mem;
import types;

typedef types.uint8_t  u8;
typedef types.uint16_t u16;
typedef types.uint32_t u32;
typedef types.uint64_t u64;

extern void kprintf(const char *fmt, ...);
extern void virtio_net_init(void);
extern u32 virtio_net_present(void);
extern void virtio_net_mac(u8 *out);
extern u32 virtio_net_tx(const void *frame, u32 len);
extern u64 virtio_net_rx_take(u32 *slot_out, u32 *len_out);
extern void virtio_net_rx_post_slot(u32 slot);
extern u32 virtio_net_tx_submit(u64 buf_phys, u32 len);
extern u32 virtio_net_tx_poll_completed(u32 max);
extern u32 virtio_net_tx_async_inflight(void);
extern u32 sched_current_pid(void);
extern u64 sched_current_as_h(void);
extern void spin_unlock(volatile u32 *lock);
extern u32 virtio_net_rx(void *frame, u32 maxlen);
extern void virtio_net_msix_selftest(void);
extern void sched_yield(void);
extern void select_kick(void);
extern u64 sched_clock_ticks(void);
extern u64 sched_current_as_h(void);
extern u32 sched_fd_alloc(void);
extern void sched_fd_set(u32 idx, u32 fh);
extern u32 sched_fd_get(u32 idx);
extern u32 sched_should_eintr(void);
extern void cpu_cli(void);
extern void cpu_sti(void);
extern u64 cpu_irq_save(void);
extern void cpu_irq_restore(u64 flags);
extern void spin_lock(volatile u32 *lock);
extern void spin_unlock(volatile u32 *lock);
extern u32 kthread_create(u64 entry, u64 arg);
extern void sched_sleep_unlock_spin(u64 chan, volatile u32 *lock);
extern void sched_wakeup(u64 chan);
/* Atomic exchange returns the OLD word: zero acquires, one was busy. */
extern u32 spin_test_and_set(volatile u32 *lock);

struct kmutex {
    u32 locked;
    u32 owner;
};

struct wait_queue_head {
    u32 pad;
};

extern void kmutex_init(struct kmutex *m);
extern void kmutex_lock(struct kmutex *m);
extern void kmutex_unlock(struct kmutex *m);
extern void wait_queue_init(struct wait_queue_head *wq);
extern void wait_queue_wake(struct wait_queue_head *wq);
extern void wait_queue_sleep_unlock(struct wait_queue_head *wq, struct kmutex *m);
extern void wait_queue_sleep_unlock_spin(struct wait_queue_head *wq,
                                        struct kmutex *m, volatile u32 *lock);

/* ---------------------------------------------------------------------------
 * Minimal L2/L3 + BSD-ish UDP/TCP sockets.
 *
 * Addressing: DHCP DISCOVER/REQUEST against QEMU user-net (fallback to
 *   static 10.0.2.15/24, gw 10.0.2.2, dns 10.0.2.2 if lease fails).
 *   Lease option 51 arms T1/T2 renew/rebind timers on the 100Hz tick.
 * ICMP echo (sys_ping); UDP socket/bind/connect/sendto/recvfrom;
 * TCP 3-way handshake, listen/accept, and byte-stream send/recv
 * (loopback fully exercised; SYN/data retransmit via 100Hz timer).
 *
 * Blocking: per-sock kmutex + wait_queue_head (same pattern as pipe/tty).
 * recv/accept/connect use wait_queue_sleep_unlock; RX/state paths wake via
 * wait_queue_wake without taking the mutex (IRQ-safe: net_poll from ISR).
 * ------------------------------------------------------------------------- */

enum {
    ETH_TYPE_IP   = 0x0800,
    ETH_TYPE_ARP  = 0x0806,
    ARP_OP_REQ    = 1,
    ARP_OP_REP    = 2,
    IP_PROTO_ICMP = 1,
    IP_PROTO_TCP  = 6,
    IP_PROTO_UDP  = 17,
    ICMP_ECHO_REP = 0,
    ICMP_ECHO_REQ = 8,
    ETH_HDR       = 14,
    ARP_LEN       = 28,
    IP_HDR        = 20,
    ICMP_HDR      = 8,
    UDP_HDR       = 8,
    FRAME_MAX     = 1514,
    ARP_CACHE     = 8,
    PING_DATA_LEN = 32,

    AF_INET       = 2,
    SOCK_STREAM   = 1,
    SOCK_DGRAM    = 2,
    IPPROTO_IP    = 0,
    IPPROTO_TCP   = 6,
    IPPROTO_UDP   = 17,

    FH_SOCK_BASE  = 0x20000000u,
    FD_BAD        = 0xFFFFFFFF,
    MAX_SOCKS     = 48,
    SOCK_RXQ      = 8,
    UDP_MAX_PAYLOAD = 1400,
    TCP_HDR       = 20,
    TCP_MAX_PAYLOAD = 1360,
    LOOPBACK_IP   = 0x7F000001u, /* 127.0.0.1 */
    TCP_RX_CAP    = 16384,
    TCP_BACKLOG   = 16,
    SOCK_NONBLOCK_F = 0x800,
    SOCK_CLOEXEC_F  = 0x80000,
    MSG_DONTWAIT_F  = 0x40,
    SOCKADDR_IN_LEN = 16,
    EPHEMERAL_BASE = 49152,
    EPHEMERAL_MAX  = 65535,

    /* TCP states (subset) */
    TCPS_CLOSED      = 0,
    TCPS_LISTEN      = 1,
    TCPS_SYN_SENT    = 2,
    TCPS_SYN_RCVD    = 3,
    TCPS_ESTABLISHED = 4,
    TCPS_CLOSE_WAIT  = 5,
    TCPS_LAST_ACK    = 6,
    TCPS_FIN_WAIT    = 7,

    TCPF_FIN = 0x01,
    TCPF_SYN = 0x02,
    TCPF_RST = 0x04,
    TCPF_PSH = 0x08,
    TCPF_ACK = 0x10,

    SHUT_RD = 0,
    SHUT_WR = 1,
    SHUT_RDWR = 2
};

struct arp_entry {
    u32 ip;
    u8  mac[6];
    u32 used;
};

struct udp_pkt {
    u32 src_ip;
    u16 src_port;
    u16 len;
    u8  data[UDP_MAX_PAYLOAD];
};

struct sock {
    u32 used;
    u32 refs;
    u32 closing; /* prevents reuse while final-close TX/wakeup completes */
    u32 type;          /* SOCK_DGRAM / SOCK_STREAM */
    u32 bound;
    u32 connected;
    u16 local_port;
    u32 local_ip;      /* host order; 0 = INADDR_ANY */
    u32 peer_ip;       /* host order */
    u16 peer_port;
    u32 rx_head;
    u32 rx_tail;
    u32 rx_count;
    struct udp_pkt rxq[SOCK_RXQ];
    /* TCP */
    u32 tcp_state;
    u32 snd_una;       /* first unacked seq (= next seq for our minimal stack) */
    u32 snd_nxt;
    u32 rcv_nxt;
    u32 iss;
    u32 irs;
    u32 listen_parent; /* slot of LISTEN parent; 0 = none */
    u32 accept_head;
    u32 accept_tail;
    u32 accept_count;
    u32 accept_q[TCP_BACKLOG];
    volatile u32 rx_lock; /* IRQ producer / SMP reader condition lock */
    u32 s_head;
    u32 s_tail;
    u32 s_count;
    u8  sbuf[TCP_RX_CAP];
    u32 peer_fin;      /* saw FIN; recv returns 0 after drain */
    u32 shut_rd;       /* shutdown(SHUT_RD): discard further RX */
    u32 shut_wr;       /* shutdown(SHUT_WR): no more TX / send FIN */
    u32 reuseaddr;     /* SO_REUSEADDR hint (bind helper) */
    u32 nonblock;      /* SOCK_NONBLOCK / O_NONBLOCK */
    u32 peer_win;      /* peer advertised TCP receive window */
    u32 so_error;      /* pending async socket error (SO_ERROR) */
    /* Retransmit of last unacked segment (SYN or data). */
    u32 rexmit_due;    /* elapsed-clock deadline; 0 = idle */
    u32 rexmit_seq;
    u8  rexmit_flags;
    u16 rexmit_len;
    u8  rexmit_buf[TCP_MAX_PAYLOAD];
    struct kmutex lock;
    struct wait_queue_head wait;
};

static u8  local_mac[6];
static u32 local_ip;                 /* host order */
static u32 netmask;
static u32 gateway_ip;
static u32 dns_ip;                   /* host order; from DHCP or default */
static u32 dhcp_pending;             /* accept DHCP replies (init/renew) */
static u32 dhcp_xid;
static u32 dhcp_offer_ip;
static u32 dhcp_server_ip;
static u32 dhcp_got_offer;
static u32 dhcp_got_ack;
static u32 dhcp_offer_mask;
static u32 dhcp_offer_gw;
static u32 dhcp_offer_dns;
static u32 dhcp_offer_lease;         /* option 51 seconds; 0 = default */
static u32 dhcp_state;               /* 0 idle/static, 1 bound, 2 renew, 3 rebind */
static u32 dhcp_t1_tick;             /* elapsed-clock deadline for T1 */
static u32 dhcp_t2_tick;
static u32 dhcp_exp_tick;            /* lease expiry */
static u32 dhcp_next_xmit_tick;      /* renew/rebind retransmit pacing */
static u32 net_up;
static struct arp_entry arp_tab[ARP_CACHE];
static u8  rx_frame[FRAME_MAX];
static volatile u32 net_rx_busy;
static volatile u32 net_timer_busy;
static volatile u32 sock_table_lock;
/* Hard IRQs must not build protocol/packet frames on an interrupted syscall
 * stack. RX already has one drain owner; defer that drain and timer TX to a
 * sleeping kernel worker, without disabling NIC IRQs or AP preemption. */
static volatile u32 net_work_lock;
static u32 net_work_pending;
static u32 net_worker_ready;
static u16 ping_id;
static u16 ping_seq;
static u32 ping_waiting;
static u32 ping_got_reply;
static u32 ping_target;
static struct sock socks[MAX_SOCKS];
static u16 next_eph = EPHEMERAL_BASE;

/* ---------------------------------------------------------------------------
 * RAW zero-copy device rings (AF_XDP / umem analogue)
 *
 * Each ring owns one contiguous frame pool (32 x 2048 B, buddy order 4)
 * plus one shared control page. The pool is mapped read-write into the
 * owner's address space, so packet bytes live ONCE in DMA-visible memory:
 *
 *   RX  zero-copy: the net worker takes completed driver buffers
 *       (virtio_net_rx_take — no copy), publishes (slot,len) into the
 *       control-page RX ring, and the user reads the frame bytes in place
 *       from the mapped pool. Consumed slots return via the slot-flag
 *       array (single-word atomic exchanges from both sides).
 *   TX  zero-copy: the user writes a frame into a pool slot, publishes
 *       (slot,len) on the TX ring and kicks; the kernel chains the SAME
 *       physical buffer into the NIC asynchronously (virtio_net_tx_submit
 *       — no staging copy, no spin). Frames addressed to the host stack
 *       loop back through the RX ring in the kick instead, giving a
 *       deterministic zero-copy turnaround without any responder.
 *
 * Single-producer/single-consumer per direction: the kernel is the only RX
 * producer and TX consumer; the owner process is the only RX consumer and
 * TX producer. Slot flags are one-word atomic exchanges, so the pool is
 * shared lock-free between kernel and user. The easy path (sockets above)
 * is untouched and keeps per-socket locks.
 * ------------------------------------------------------------------------- */
enum {
    RAW_MAX        = 2,
    RAW_FRAMES     = 32,
    RAW_FRAME_SIZE = 2048,
    RAW_ORDER      = 4,              /* 16 pages = RAW_FRAMES * RAW_FRAME_SIZE */
    RAW_MAGIC      = 0x52415730u,    /* "RAW0"                                 */
    /* Control-page layout, all values are u32 INDEXES (c[RAWO_x]): the
     * kernel and the mapped user page share this table verbatim. */
    RAWO_MAGIC       = 0,
    RAWO_COUNT       = 1,
    RAWO_FSIZE       = 2,
    RAWO_IP          = 3,            /* host-order local IP                    */
    RAWO_MAC         = 4,            /* 6 bytes spanning indexes 4..5          */
    RAWO_RX_PROD     = 6,            /* kernel                                 */
    RAWO_RX_CONS     = 7,            /* user                                   */
    RAWO_RX_SLOT     = 8,            /* RAW_FRAMES entries                     */
    RAWO_RX_LEN      = 40,
    RAWO_TX_PROD     = 72,           /* user                                   */
    RAWO_TX_CONS     = 73,           /* kernel                                 */
    RAWO_TX_SLOT     = 74,
    RAWO_TX_LEN      = 106,
    RAWO_SLOT_FLAG   = 138,          /* 0 free / 1 in use; xchg discipline     */
    RAWO_ST_TXLOCAL  = 170,
    RAWO_ST_TXWIRE   = 171,
    RAWO_ST_RXDROP   = 172,
    RAWO_ST_TXDONE   = 173,
    RAWO_POOL_LO     = 174
};

struct raw_ring {
    u32 used;
    u32 owner_pid;
    u64 ctrl_page;                 /* physical                                */
    volatile u32 *ctrl;            /* HHDM alias                              */
    u64 frame_pool;                /* physical base of RAW_FRAMES slots       */
    volatile u32 raw_lock;         /* serialises kick/close against worker    */
};

static struct raw_ring raw_rings[RAW_MAX];
static u32 raw_rr;                 /* delivery round-robin over open rings    */

static void raw_slot_release(volatile u32 *ctrl, u32 slot) {
    ctrl[RAWO_SLOT_FLAG + slot] = 0;
}

/* Kernel RX producer: publish one completed buffer to open rings. A slot
 * is handed to exactly one ring (exclusive ownership); with no ring open,
 * or when the ring is full, the buffer returns to the driver immediately. */
static void raw_deliver(u32 slot, u32 len) {
    u32 tried;
    for (tried = 0; tried < RAW_MAX; tried++) {
        struct raw_ring *r = &raw_rings[(raw_rr + tried) % RAW_MAX];
        volatile u32 *c;
        u32 prod;
        u32 cons;
        u32 i;
        if (!r->used || r->ctrl == 0) {
            continue;
        }
        c = r->ctrl;
        prod = c[RAWO_RX_PROD];
        cons = c[RAWO_RX_CONS];
        if (prod - cons >= RAW_FRAMES) {
            c[RAWO_ST_RXDROP] = c[RAWO_ST_RXDROP] + 1;
            virtio_net_rx_post_slot(slot);      /* backpressure: drop */
            return;
        }
        i = prod % RAW_FRAMES;
        c[RAWO_RX_SLOT + i] = slot;
        c[RAWO_RX_LEN + i] = len;
        c[RAWO_RX_PROD] = prod + 1;
        raw_rr = (raw_rr + 1) % RAW_MAX;
        return;
    }
    virtio_net_rx_post_slot(slot);              /* nobody listening */
}

/* TX: recycle completed wire submissions, then process pending entries in
 * order — local destinations loop back through the RX ring (same physical
 * buffer, zero-copy turnaround), everything else chains into the NIC
 * asynchronously. Processing stops at the first wire submission so ring
 * order equals completion order. Returns entries processed. */
static u32 raw_kick_locked(struct raw_ring *r, u32 max) {
    volatile u32 *c = r->ctrl;
    u32 cons;
    u32 prod;
    u32 processed = 0;
    u32 recycled;
    recycled = virtio_net_tx_poll_completed(max);
    c[RAWO_TX_CONS] = c[RAWO_TX_CONS] + recycled;
    c[RAWO_ST_TXDONE] = c[RAWO_ST_TXDONE] + recycled;
    cons = c[RAWO_TX_CONS];
    prod = c[RAWO_TX_PROD];
    while (processed < max && cons != prod) {
        u32 i = cons % RAW_FRAMES;
        u32 slot = c[RAWO_TX_SLOT + i];
        u32 len = c[RAWO_TX_LEN + i];
        u64 frame_va = HHDM_BASE_NC + r->frame_pool + (u64)slot * RAW_FRAME_SIZE;
        if (len >= 34 && get16((const u8 *)frame_va + 12) == ETH_TYPE_IP) {
            u32 dst_ip = get32((const u8 *)frame_va + 30);
            if (is_local_dst(dst_ip)) {
                /* Local: protocol path sees the frame in place, then the
                 * same buffer is published on the RX ring zero-copy. */
                handle_ip((const u8 *)frame_va + ETH_HDR, len - ETH_HDR,
                          (const u8 *)frame_va + 6);
                raw_deliver(slot, len);
                c[RAWO_ST_TXLOCAL] = c[RAWO_ST_TXLOCAL] + 1;
                cons = cons + 1;
                c[RAWO_TX_CONS] = cons;
                processed = processed + 1;
                continue;
            }
        }
        if (!virtio_net_tx_submit(r->frame_pool + (u64)slot * RAW_FRAME_SIZE,
                                  len)) {
            break;                             /* descriptors exhausted */
        }
        c[RAWO_ST_TXWIRE] = c[RAWO_ST_TXWIRE] + 1;
        processed = processed + 1;             /* submitted (completes later) */
        /* Wire completion arrives via a later kick; cons stays until then,
         * so ordering between wire and local completions is preserved. */
        break;
    }
    return processed;
}

u64 sys_raw_create(void) {
    u32 i;
    u32 idx = RAW_MAX;
    struct raw_ring *r = 0;
    for (i = 0; i < RAW_MAX; i++) {
        if (!raw_rings[i].used) {
            r = &raw_rings[i];
            idx = i;
            break;
        }
    }
    if (r == 0) {
        return (u64)(-1);                      /* EBUSY-ish: rings exhausted */
    }
    r->ctrl_page = mem.pmm_alloc_page();
    r->frame_pool = mem.pmm_alloc_pages((u32)RAW_ORDER);
    if (r->ctrl_page == 0 || r->frame_pool == 0) {
        if (r->ctrl_page) mem.pmm_free_page(r->ctrl_page);
        if (r->frame_pool) mem.pmm_free_pages(r->frame_pool, (u32)RAW_ORDER);
        r->ctrl_page = 0;
        r->frame_pool = 0;
        return (u64)(-12);                     /* ENOMEM */
    }
    r->ctrl = (volatile u32 *)(HHDM_BASE_NC + r->ctrl_page);
    for (i = 0; i < RAW_PAGE/4; i++) {
        r->ctrl[i] = 0;
    }
    r->ctrl[RAWO_MAGIC] = RAW_MAGIC;
    r->ctrl[RAWO_COUNT] = RAW_FRAMES;
    r->ctrl[RAWO_FSIZE] = RAW_FRAME_SIZE;
    r->ctrl[RAWO_IP] = local_ip;
    for (i = 0; i < 6; i++) {
        *((volatile u8 *)&r->ctrl[RAWO_MAC] + i) = local_mac[i];  /* idx 4 = byte 16 */
    }
    r->owner_pid = sched_current_pid();
    r->used = 1;
    r->raw_lock = 0;
    (void)i;
    return (u64)(idx + 1);                     /* handle 1..RAW_MAX */
}

u64 sys_raw_map(u64 handle, u64 uva) {
    struct raw_ring *r;
    u64 as;
    u32 idx = (u32)handle;
    if (idx == 0 || idx > RAW_MAX) {
        return (u64)(-9);
    }
    r = &raw_rings[idx - 1];
    if (!r->used || r->owner_pid != sched_current_pid()) {
        return (u64)(-9);
    }
    if ((uva & 0xFFF) != 0) {
        return (u64)(-22);
    }
    as = sched_current_as_h();
    if (as == 0) {
        return (u64)(-9);
    }
    if (!mem.as_map_phys_h(as, uva, RAW_PAGE, r->ctrl_page)) {
        return (u64)(-14);
    }
    if (!mem.as_map_phys_h(as, uva + RAW_PAGE,
                           (u64)RAW_FRAMES * RAW_FRAME_SIZE, r->frame_pool)) {
        return (u64)(-14);
    }
    r->ctrl = (volatile u32 *)(HHDM_BASE_NC + r->ctrl_page);
    r->ctrl[RAWO_IP] = local_ip;               /* refresh post-DHCP */
    return 0;
}

/* Kick: recycle wire completions, then process pending TX entries in
 * order. Concurrent kicks on the same ring are serialised by raw_lock;
 * different rings kick independently on different CPUs. */
u64 sys_raw_tx_kick(u64 handle, u64 max) {
    struct raw_ring *r;
    u32 idx = (u32)handle;
    u64 irq;
    u32 n;
    if (idx == 0 || idx > RAW_MAX) {
        return (u64)(-9);
    }
    r = &raw_rings[idx - 1];
    if (!r->used || r->owner_pid != sched_current_pid() || r->ctrl == 0) {
        return (u64)(-9);
    }
    if (max > RAW_FRAMES) {
        max = RAW_FRAMES;
    }
    irq = cpu_irq_save();
    if (spin_test_and_set(&r->raw_lock)) {
        cpu_irq_restore(irq);
        return 0;                              /* another kick in flight */
    }
    n = raw_kick_locked(r, (u32)max);
    spin_unlock(&r->raw_lock);
    cpu_irq_restore(irq);
    return (u64)n;
}

/* Close: the owner munmaps its range first; the kernel returns every
 * buffer that is still parked in the RX ring or pending on TX to the
 * driver, then releases the ring. */
u64 sys_raw_close(u64 handle) {
    struct raw_ring *r;
    volatile u32 *c;
    u32 idx = (u32)handle;
    u64 irq;
    u32 i;
    u32 inflight;
    if (idx == 0 || idx > RAW_MAX) {
        return (u64)(-9);
    }
    r = &raw_rings[idx - 1];
    if (!r->used || r->owner_pid != sched_current_pid()) {
        return (u64)(-9);
    }
    irq = cpu_irq_save();
    if (spin_test_and_set(&r->raw_lock)) {
        cpu_irq_restore(irq);
        return 0;                              /* retry after in-flight kick */
    }
    c = r->ctrl;
    if (c != 0) {
        /* RX entries parked for the user return to the driver. */
        u32 prod = c[RAWO_RX_PROD];
        u32 cons = c[RAWO_RX_CONS];
        while (cons != prod) {
            virtio_net_rx_post_slot(c[RAWO_RX_SLOT + (cons % RAW_FRAMES)]);
            cons = cons + 1;
        }
        /* TX entries submitted to the driver complete asynchronously; poll
         * hard here (bounded) so their buffers are simply dropped. */
        inflight = virtio_net_tx_async_inflight();
        while (inflight > 0) {
            if (virtio_net_tx_poll_completed((u32)inflight) == 0) break;
            inflight = virtio_net_tx_async_inflight();
        }
        for (i = 0; i < RAW_FRAMES; i++) {
            c[RAWO_SLOT_FLAG + i] = 0;
        }
    }
    r->used = 0;
    r->owner_pid = 0;
    r->ctrl = 0;
    spin_unlock(&r->raw_lock);
    cpu_irq_restore(irq);
    mem.pmm_free_page(r->ctrl_page);
    mem.pmm_free_pages(r->frame_pool, (u32)RAW_ORDER);
    r->ctrl_page = 0;
    r->frame_pool = 0;
    return 0;
}


static const u64 HHDM_BASE_NC = 0xFFFF800000000000ULL;  /* direct map   */
static const u32 RAW_PAGE = 4096;

/* True if dst is our QEMU lease or IPv4 loopback. */
static u32 is_local_dst(u32 ip) {
    return ip == local_ip || ip == LOOPBACK_IP;
}

static void handle_tcp(u32 src_ip, u32 dst_ip, const u8 *tcp, u32 len);
/* IRQ-side notification only: no protocol processing or packet locals.
 * The condition lock also covers sleep publication, so a remote IRQ cannot
 * land between the worker's empty check and its wait registration. */
void net_schedule_work(void) {
    u64 irq;
    u32 wake;
    if (!net_up) return;
    irq = cpu_irq_save();
    spin_lock(&net_work_lock);
    wake = net_worker_ready && !net_work_pending;
    net_work_pending = 1;
    spin_unlock(&net_work_lock);
    if (wake) sched_wakeup((u64)&net_work_pending);
    cpu_irq_restore(irq);
}

static u32 net_work_take(void) {
    u64 irq = cpu_irq_save();
    spin_lock(&net_work_lock);
    if (!net_work_pending) {
        sched_sleep_unlock_spin((u64)&net_work_pending, &net_work_lock);
        cpu_irq_restore(irq);
        return 0;
    }
    net_work_pending = 0;
    spin_unlock(&net_work_lock);
    cpu_irq_restore(irq);
    return 1;
}

static void net_worker(u64 arg) {
    for (;;) {
        if (!net_work_take()) continue;
        net_tcp_timer();
        net_poll();
    }
}

/* Boot DHCP/selftests explicitly poll before the scheduler is available.
 * Start the sleeping bottom half only after sched_init/as_selftest. */
u32 net_start_worker(void) {
    u64 irq;
    u32 slot;
    if (!net_up) return 1;
    irq = cpu_irq_save();
    spin_lock(&net_work_lock);
    if (net_worker_ready) {
        spin_unlock(&net_work_lock); cpu_irq_restore(irq); return 1;
    }
    net_work_pending = 1;
    spin_unlock(&net_work_lock);
    cpu_irq_restore(irq);
    slot = kthread_create((u64)net_worker, 0);
    if (slot == 0xFFFFFFFFu) {
        kprintf("[NET] [FAIL] cannot create deferred RX/timer worker\n");
        return 0;
    }
    irq = cpu_irq_save();
    spin_lock(&net_work_lock);
    net_worker_ready = 1;
    net_work_pending = 1;
    spin_unlock(&net_work_lock);
    sched_wakeup((u64)&net_work_pending);
    cpu_irq_restore(irq);
    kprintf("[NET] deferred RX/timer worker ready\n");
    return 1;
}

static u32 resolve_mac(u32 ip, u8 *mac_out);
static u32 tcp_tx_seg(u16 sport, u32 dst_ip, u16 dport,
                      u32 seq, u32 ack, u8 flags,
                      const u8 *payload, u16 plen);
static u32 tcp_tx_seg_ex(u16 sport, u32 dst_ip, u16 dport,
                         u32 seq, u32 ack, u8 flags,
                         const u8 *payload, u16 plen, u32 allow_arp);


static u16 checksum(const u8 *data, u32 len) {
    u32 sum = 0;
    u32 i = 0;
    while (i + 1 < len) {
        sum += ((u32)data[i] << 8) | (u32)data[i + 1];
        i += 2;
    }
    if (i < len) {
        sum += ((u32)data[i] << 8);
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (u16)(~sum);
}

static void mac_copy(u8 *dst, const u8 *src) {
    u32 i;
    for (i = 0; i < 6; i++) {
        dst[i] = src[i];
    }
}

static void mac_set_bcast(u8 *dst) {
    u32 i;
    for (i = 0; i < 6; i++) {
        dst[i] = 0xFF;
    }
}

static void put16(u8 *p, u16 v) {
    p[0] = (u8)(v >> 8);
    p[1] = (u8)(v & 0xFF);
}
static void put32(u8 *p, u32 v) {
    p[0] = (u8)(v >> 24);
    p[1] = (u8)(v >> 16);
    p[2] = (u8)(v >> 8);
    p[3] = (u8)(v & 0xFF);
}
static u16 get16(const u8 *p) {
    return (u16)(((u16)p[0] << 8) | (u16)p[1]);
}
static u32 get32(const u8 *p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3];
}

static void mem_zero(void *dst, u32 n) {
    u8 *p = (u8 *)dst;
    u32 i;
    for (i = 0; i < n; i++) {
        p[i] = 0;
    }
}

static void arp_learn(u32 ip, const u8 *mac) {
    u32 i;
    for (i = 0; i < ARP_CACHE; i++) {
        if (arp_tab[i].used && arp_tab[i].ip == ip) {
            mac_copy(arp_tab[i].mac, mac);
            return;
        }
    }
    for (i = 0; i < ARP_CACHE; i++) {
        if (!arp_tab[i].used) {
            arp_tab[i].used = 1;
            arp_tab[i].ip = ip;
            mac_copy(arp_tab[i].mac, mac);
            return;
        }
    }
    arp_tab[0].used = 1;
    arp_tab[0].ip = ip;
    mac_copy(arp_tab[0].mac, mac);
}

static u32 arp_lookup(u32 ip, u8 *mac_out) {
    u32 i;
    for (i = 0; i < ARP_CACHE; i++) {
        if (arp_tab[i].used && arp_tab[i].ip == ip) {
            mac_copy(mac_out, arp_tab[i].mac);
            return 1;
        }
    }
    return 0;
}

static u32 eth_send(const u8 *dst_mac, u16 ethertype, const u8 *payload, u32 plen) {
    u8 tx_frame[FRAME_MAX];
    u32 i;
    if (ETH_HDR + plen > FRAME_MAX) {
        return 0;
    }
    mac_copy(tx_frame + 0, dst_mac);
    mac_copy(tx_frame + 6, local_mac);
    put16(tx_frame + 12, ethertype);
    for (i = 0; i < plen; i++) {
        tx_frame[ETH_HDR + i] = payload[i];
    }
    return virtio_net_tx(tx_frame, ETH_HDR + plen);
}

static u32 arp_send(u16 op, u32 tip, const u8 *tmac) {
    u8 pkt[ARP_LEN];
    u8 bcast[6];
    u32 i;
    for (i = 0; i < ARP_LEN; i++) {
        pkt[i] = 0;
    }
    put16(pkt + 0, 1);
    put16(pkt + 2, ETH_TYPE_IP);
    pkt[4] = 6;
    pkt[5] = 4;
    put16(pkt + 6, op);
    mac_copy(pkt + 8, local_mac);
    put32(pkt + 14, local_ip);
    if (tmac) {
        mac_copy(pkt + 18, tmac);
    }
    put32(pkt + 24, tip);
    if (op == ARP_OP_REQ) {
        mac_set_bcast(bcast);
        return eth_send(bcast, ETH_TYPE_ARP, pkt, ARP_LEN);
    }
    return eth_send(tmac, ETH_TYPE_ARP, pkt, ARP_LEN);
}

static void handle_arp(const u8 *pkt, u32 len) {
    u16 op;
    u32 sip;
    u32 tip;
    u8 smac[6];
    if (len < ARP_LEN) {
        return;
    }
    if (get16(pkt + 0) != 1 || get16(pkt + 2) != ETH_TYPE_IP) {
        return;
    }
    if (pkt[4] != 6 || pkt[5] != 4) {
        return;
    }
    op = get16(pkt + 6);
    mac_copy(smac, pkt + 8);
    sip = get32(pkt + 14);
    tip = get32(pkt + 24);
    arp_learn(sip, smac);
    if (op == ARP_OP_REQ && tip == local_ip) {
        arp_send(ARP_OP_REP, sip, smac);
    }
}

static u32 ip_send(u32 dst_ip, u8 proto, const u8 *payload, u32 plen, const u8 *dst_mac) {
    u8 ippkt[FRAME_MAX];
    u32 total = IP_HDR + plen;
    u32 i;
    u16 csum;
    if (total > FRAME_MAX - ETH_HDR) {
        return 0;
    }
    for (i = 0; i < total; i++) {
        ippkt[i] = 0;
    }
    ippkt[0] = 0x45;
    put16(ippkt + 2, (u16)total);
    put16(ippkt + 4, ping_id);
    ippkt[8] = 64;
    ippkt[9] = proto;
    put32(ippkt + 12, local_ip);
    put32(ippkt + 16, dst_ip);
    csum = checksum(ippkt, IP_HDR);
    put16(ippkt + 10, csum);
    for (i = 0; i < plen; i++) {
        ippkt[IP_HDR + i] = payload[i];
    }
    return eth_send(dst_mac, ETH_TYPE_IP, ippkt, total);
}

static void handle_icmp(u32 src_ip, const u8 *icmp, u32 len, const u8 *src_mac) {
    u8 reply[FRAME_MAX];
    u32 i;
    u16 csum;
    if (len < ICMP_HDR) {
        return;
    }
    if (icmp[0] == ICMP_ECHO_REQ) {
        for (i = 0; i < len; i++) {
            reply[i] = icmp[i];
        }
        reply[0] = ICMP_ECHO_REP;
        put16(reply + 2, 0);
        csum = checksum(reply, len);
        put16(reply + 2, csum);
        ip_send(src_ip, IP_PROTO_ICMP, reply, len, src_mac);
        return;
    }
    if (icmp[0] == ICMP_ECHO_REP && ping_waiting) {
        u16 id = get16(icmp + 4);
        u16 seq = get16(icmp + 6);
        if (id == ping_id && seq == ping_seq && src_ip == ping_target) {
            ping_got_reply = 1;
            ping_waiting = 0;
        }
    }
}

/* ---------------- sockets (UDP) ---------------- */

u32 sock_fh_is(u32 fh) {
    return (fh & FH_SOCK_BASE) != 0 && (fh & 0xC0000000u) == 0;
}

static u32 sock_slot(u32 fh) {
    return fh & ~FH_SOCK_BASE;
}

static struct sock *sock_from_fh(u32 fh) {
    u32 s;
    if (!sock_fh_is(fh)) {
        return 0;
    }
    s = sock_slot(fh);
    if (s >= MAX_SOCKS || !socks[s].used) {
        return 0;
    }
    return &socks[s];
}

/* Wake sleepers on this sock; IRQ-safe (no kmutex). */
static void sock_wake(struct sock *sk) {
    if (sk == 0) {
        return;
    }
    wait_queue_wake(&sk->wait);
    select_kick();
}

static void sock_locks_init(struct sock *sk) {
    kmutex_init(&sk->lock);
    wait_queue_init(&sk->wait);
}

void sock_retain(u32 fh) {
    u64 irq = cpu_irq_save();
    struct sock *sk;
    spin_lock(&sock_table_lock);
    sk = sock_from_fh(fh);
    if (sk) sk->refs++;
    spin_unlock(&sock_table_lock);
    cpu_irq_restore(irq);
}

u32 sock_close(u32 fh) {
    u64 irq = cpu_irq_save();
    struct sock *sk;
    u32 seq;
    u32 send_fin = 0;
    /* Exclude in-flight wire dispatch before making a slot reusable. */
    spin_lock(&net_rx_busy);
    spin_lock(&sock_table_lock);
    sk = sock_from_fh(fh);
    if (!sk || sk->refs > 1) {
        if (sk) sk->refs--;
        spin_unlock(&sock_table_lock); spin_unlock(&net_rx_busy);
        cpu_irq_restore(irq); return sk != 0;
    }
    spin_lock(&sk->rx_lock);
    sk->used = 0; sk->closing = 1; sk->refs = 0;
    spin_unlock(&sk->rx_lock);
    spin_unlock(&sock_table_lock);
    seq = sk->snd_nxt;
    if (sk->type == SOCK_STREAM && (sk->tcp_state == TCPS_ESTABLISHED
                                    || sk->tcp_state == TCPS_CLOSE_WAIT)) {
        sk->snd_nxt++;
        send_fin = 1;
    }
    if (send_fin) tcp_tx_seg(sk->local_port, sk->peer_ip, sk->peer_port,
                            seq, sk->rcv_nxt, (u8)(TCPF_FIN | TCPF_ACK), 0, 0);
    spin_lock(&sk->rx_lock);
    sk->rx_count = 0; sk->rx_head = 0; sk->rx_tail = 0;
    sk->s_count = 0; sk->tcp_state = TCPS_CLOSED;
    sk->rexmit_due = 0; sk->rexmit_len = 0;
    spin_unlock(&sk->rx_lock);
    spin_unlock(&net_rx_busy);
    /* Never hold the table lock across scheduler wakeups (fork retains FDs
     * while holding the scheduler lock). Keep this slot reserved until done. */
    sock_wake(sk);
    spin_lock(&sock_table_lock); sk->closing = 0; spin_unlock(&sock_table_lock);
    cpu_irq_restore(irq);
    return 1;
}

static u32 sock_alloc_slot(void) {
    u64 irq = cpu_irq_save();
    u32 i;
    spin_lock(&sock_table_lock);
    for (i = 1; i < MAX_SOCKS; i++) {
        if (!socks[i].used && !socks[i].closing) {
            /* rx_lock exists for the lifetime of the table, including free
             * slots inspected by an AP timer. Never memset a live lock. */
            u32 off = (u32)((u64)&socks[i].rx_lock - (u64)&socks[i]);
            spin_lock(&socks[i].rx_lock);
            mem_zero(&socks[i], off);
            mem_zero((u8 *)&socks[i].rx_lock + sizeof(u32),
                     (u32)sizeof(struct sock) - off - sizeof(u32));
            socks[i].used = 1;
            socks[i].refs = 1;
            sock_locks_init(&socks[i]);
            spin_unlock(&socks[i].rx_lock);
            spin_unlock(&sock_table_lock); cpu_irq_restore(irq);
            return i;
        }
    }
    spin_unlock(&sock_table_lock); cpu_irq_restore(irq);
    return 0;
}

static u16 alloc_ephemeral(void) {
    u64 irq = cpu_irq_save();
    u32 tries;
    spin_lock(&sock_table_lock);
    for (tries = 0; tries < 16384; tries++) {
        u16 p = next_eph;
        u32 i;
        u32 taken = 0;
        if (next_eph >= EPHEMERAL_MAX) {
            next_eph = EPHEMERAL_BASE;
        } else {
            next_eph = (u16)(next_eph + 1);
        }
        for (i = 1; i < MAX_SOCKS; i++) {
            if (socks[i].used && socks[i].bound && socks[i].local_port == p) {
                taken = 1;
                break;
            }
        }
        if (!taken) {
            spin_unlock(&sock_table_lock); cpu_irq_restore(irq);
            return p;
        }
    }
    spin_unlock(&sock_table_lock); cpu_irq_restore(irq);
    return 0;
}

static u32 port_in_use(u16 port, u32 except_slot) {
    u32 i;
    u32 self_reuse = 0;
    if (except_slot != 0 && except_slot < MAX_SOCKS) {
        self_reuse = socks[except_slot].reuseaddr;
    }
    for (i = 1; i < MAX_SOCKS; i++) {
        if (i == except_slot) {
            continue;
        }
        if (socks[i].used && socks[i].bound && socks[i].local_port == port) {
            /* Both ends with SO_REUSEADDR may share a port (UDP servers). */
            if (self_reuse && socks[i].reuseaddr) {
                continue;
            }
            return 1;
        }
    }
    return 0;
}

static void sock_enqueue(struct sock *sk, u32 src_ip, u16 src_port,
                         const u8 *payload, u16 plen) {
    struct udp_pkt *pkt;
    u32 i;
    if (plen > UDP_MAX_PAYLOAD) {
        plen = UDP_MAX_PAYLOAD;
    }
    if (sk->rx_count >= SOCK_RXQ) {
        /* Drop oldest. */
        sk->rx_head++;
        if (sk->rx_head >= SOCK_RXQ) {
            sk->rx_head = 0;
        }
        sk->rx_count--;
    }
    pkt = &sk->rxq[sk->rx_tail];
    pkt->src_ip = src_ip;
    pkt->src_port = src_port;
    pkt->len = plen;
    for (i = 0; i < plen; i++) {
        pkt->data[i] = payload[i];
    }
    sk->rx_tail++;
    if (sk->rx_tail >= SOCK_RXQ) {
        sk->rx_tail = 0;
    }
    sk->rx_count++;
    sock_wake(sk);
}

/* Parse DHCP options; fill offer_* globals. msgtype 2=OFFER, 5=ACK. */
static void dhcp_parse_options(const u8 *opt, u32 len, u8 *msgtype_out) {
    u32 i = 0;
    *msgtype_out = 0;
    while (i < len) {
        u8 tag = opt[i];
        u8 l;
        if (tag == 0xFF) break;
        if (tag == 0) { i++; continue; }
        if (i + 1 >= len) break;
        l = opt[i + 1];
        if (i + 2 + l > len) break;
        if (tag == 53 && l >= 1) {
            *msgtype_out = opt[i + 2];
        } else if (tag == 1 && l >= 4) {
            dhcp_offer_mask = get32(opt + i + 2);
        } else if (tag == 3 && l >= 4) {
            dhcp_offer_gw = get32(opt + i + 2);
        } else if (tag == 6 && l >= 4) {
            dhcp_offer_dns = get32(opt + i + 2);
        } else if (tag == 54 && l >= 4) {
            dhcp_server_ip = get32(opt + i + 2);
        } else if (tag == 51 && l >= 4) {
            dhcp_offer_lease = get32(opt + i + 2);
        }
        i += 2 + l;
    }
}

static void dhcp_apply_static_fallback(void);
static void dhcp_arm_lease_timers(u32 lease_secs) {
    u32 now = (u32)sched_clock_ticks();
    u32 secs = lease_secs;
    if (secs < 60) secs = 60;                  /* floor for timer math */
    if (secs > 86400u * 7u) secs = 86400u * 7u;
    dhcp_offer_lease = secs;
    /* 100 Hz ticks. */
    dhcp_t1_tick = now + (secs / 2u) * 100u;
    dhcp_t2_tick = now + ((secs * 7u) / 8u) * 100u;
    dhcp_exp_tick = now + secs * 100u;
    dhcp_next_xmit_tick = 0;
    dhcp_state = 1;                            /* BOUND */
    kprintf("[NET] DHCP timers T1=%us T2=%us expiry=%us\n",
            (u64)(secs / 2u), (u64)((secs * 7u) / 8u), (u64)secs);
}

static void dhcp_apply_ack(void) {
    local_ip = dhcp_offer_ip;
    netmask = dhcp_offer_mask ? dhcp_offer_mask : 0xFFFFFF00u;
    gateway_ip = dhcp_offer_gw ? dhcp_offer_gw : 0x0A000202u;
    dns_ip = dhcp_offer_dns ? dhcp_offer_dns : gateway_ip;
    dhcp_arm_lease_timers(dhcp_offer_lease ? dhcp_offer_lease : 3600u);
}

static void dhcp_handle_bootp(u32 src_ip, const u8 *bootp, u16 plen) {
    u32 xid;
    u32 yiaddr;
    u8 msgtype;
    (void)src_ip;
    if (!dhcp_pending || plen < 240) return;
    if (bootp[0] != 2) return;                 /* BOOTREPLY */
    xid = get32(bootp + 4);
    if (xid != dhcp_xid) return;
    /* magic cookie */
    if (bootp[236] != 0x63 || bootp[237] != 0x82 ||
        bootp[238] != 0x53 || bootp[239] != 0x63) return;
    yiaddr = get32(bootp + 16);
    dhcp_offer_mask = 0xFFFFFF00u;
    dhcp_offer_gw = 0;
    dhcp_offer_dns = 0;
    dhcp_offer_lease = 0;
    dhcp_parse_options(bootp + 240, (u32)(plen - 240), &msgtype);
    if (msgtype == 2) {                        /* DHCPOFFER */
        dhcp_offer_ip = yiaddr;
        if (dhcp_server_ip == 0) dhcp_server_ip = src_ip;
        dhcp_got_offer = 1;
    } else if (msgtype == 5) {                 /* ACK */
        if (yiaddr != 0) dhcp_offer_ip = yiaddr;
        dhcp_got_ack = 1;
        if (dhcp_state == 2 || dhcp_state == 3) {
            /* Renew/rebind success: re-arm without dropping traffic. */
            dhcp_pending = 0;
            dhcp_apply_ack();
            kprintf("[NET] DHCP lease renewed ip=%u.%u.%u.%u\n",
                    (u64)((local_ip >> 24) & 0xFF), (u64)((local_ip >> 16) & 0xFF),
                    (u64)((local_ip >> 8) & 0xFF), (u64)(local_ip & 0xFF));
        }
    } else if (msgtype == 6) {                 /* NAK */
        if (dhcp_state == 2 || dhcp_state == 3) {
            dhcp_state = 0;
            dhcp_pending = 0;
            dhcp_apply_static_fallback();
        }
    }
}

static void handle_udp(u32 src_ip, u32 dst_ip, const u8 *udp, u32 len) {
    u16 sport;
    u16 dport;
    u16 ulen;
    u32 i;
    const u8 *payload;
    u16 plen;
    (void)dst_ip;
    if (len < UDP_HDR) {
        return;
    }
    sport = get16(udp + 0);
    dport = get16(udp + 2);
    ulen = get16(udp + 4);
    if (ulen < UDP_HDR || ulen > len) {
        return;
    }
    payload = udp + UDP_HDR;
    plen = (u16)(ulen - UDP_HDR);
    if (dport == 68 && dhcp_pending) {
        dhcp_handle_bootp(src_ip, payload, plen);
        return;
    }
    for (i = 1; i < MAX_SOCKS; i++) {
        struct sock *sk = &socks[i];
        if (!sk->used || sk->type != SOCK_DGRAM || !sk->bound) {
            continue;
        }
        if (sk->local_port != dport) {
            continue;
        }
        if (sk->local_ip != 0 && sk->local_ip != dst_ip) {
            continue;
        }
        if (sk->connected) {
            if (sk->peer_ip != src_ip || sk->peer_port != sport) {
                continue;
            }
        }
        sock_enqueue(sk, src_ip, sport, payload, plen);
        return;
    }
}

static void handle_ip(const u8 *pkt, u32 len, const u8 *src_mac) {
    u8 ihl;
    u16 total;
    u8 proto;
    u32 src;
    u32 dst;
    if (len < IP_HDR) {
        return;
    }
    if ((pkt[0] >> 4) != 4) {
        return;
    }
    ihl = (u8)((pkt[0] & 0x0F) * 4);
    if (ihl < IP_HDR || len < ihl) {
        return;
    }
    total = get16(pkt + 2);
    if (checksum(pkt, ihl) != 0 || (get16(pkt + 6) & 0x3FFFu) != 0) return;
    if (total > len || total < ihl) {
        return;
    }
    proto = pkt[9];
    src = get32(pkt + 12);
    dst = get32(pkt + 16);
    arp_learn(src, src_mac);
    /* During DHCP we have no lease yet: accept broadcast and any unicast. */
    if (!dhcp_pending) {
        if (dst != local_ip && dst != 0xFFFFFFFFu && dst != LOOPBACK_IP) {
            return;
        }
    }
    if (proto == IP_PROTO_ICMP) {
        handle_icmp(src, pkt + ihl, (u32)(total - ihl), src_mac);
    } else if (proto == IP_PROTO_UDP) {
        handle_udp(src, dst, pkt + ihl, (u32)(total - ihl));
    } else if (proto == IP_PROTO_TCP) {
        handle_tcp(src, dst, pkt + ihl, (u32)(total - ihl));
    }
}


static void tcp_arm_rexmit(struct sock *sk, u32 seq, u8 flags,
                           const u8 *payload, u16 plen) {
    u64 irq = cpu_irq_save();
    u32 i;
    spin_lock(&sk->rx_lock);
    sk->rexmit_seq = seq;
    sk->rexmit_flags = flags;
    sk->rexmit_len = plen;
    for (i = 0; i < plen && i < TCP_MAX_PAYLOAD; i++) {
        sk->rexmit_buf[i] = payload[i];
    }
    /* ~500ms at 100Hz */
    sk->rexmit_due = (u32)sched_clock_ticks() + 50;
    if (!sk->rexmit_due) sk->rexmit_due = 1;
    spin_unlock(&sk->rx_lock); cpu_irq_restore(irq);
}

static void tcp_clear_rexmit(struct sock *sk) {
    u64 irq = cpu_irq_save();
    spin_lock(&sk->rx_lock);
    sk->rexmit_due = 0; sk->rexmit_len = 0;
    spin_unlock(&sk->rx_lock); cpu_irq_restore(irq);
}

/* Called from the APIC timer ISR path: retransmit unacked SYN/data. */
static void dhcp_timer_tick(void);
void net_tcp_timer(void) {
    u64 irq = cpu_irq_save();
    u32 i, now;
    if (spin_test_and_set(&net_timer_busy)) { cpu_irq_restore(irq); return; }
    dhcp_timer_tick();
    now = (u32)sched_clock_ticks();
    if (net_up) for (i = 0; i < MAX_SOCKS; i++) {
        struct sock *sk = &socks[i];
        u8 bytes[TCP_MAX_PAYLOAD];
        u32 seq, ack, ip, j, send = 0;
        u16 port, local, len;
        u8 flags;
        spin_lock(&sk->rx_lock);
        if (sk->used && sk->type == SOCK_STREAM && sk->rexmit_due
            && (int)(now - sk->rexmit_due) >= 0) {
            if (sk->tcp_state == TCPS_SYN_SENT || sk->tcp_state == TCPS_SYN_RCVD
                || sk->tcp_state == TCPS_ESTABLISHED || sk->tcp_state == TCPS_CLOSE_WAIT
                || sk->tcp_state == TCPS_FIN_WAIT || sk->tcp_state == TCPS_LAST_ACK) {
                seq=sk->rexmit_seq; ack=sk->rcv_nxt; ip=sk->peer_ip;
                port=sk->peer_port; local=sk->local_port; len=sk->rexmit_len;
                flags=sk->rexmit_flags;
                for(j=0;j<len;j++) bytes[j]=sk->rexmit_buf[j];
                sk->rexmit_due=now+50; if(!sk->rexmit_due)sk->rexmit_due=1;
                send=1;
            } else { sk->rexmit_due=0; sk->rexmit_len=0; }
        }
        spin_unlock(&sk->rx_lock);
        /* Snapshot is independent of socket reuse; never hold a state lock
         * across TX (which can deliver synchronous loopback input). */
        if(send) tcp_tx_seg_ex(local,ip,port,seq,ack,flags,bytes,len,0);
    }
    spin_unlock(&net_timer_busy); cpu_irq_restore(irq);
}

void net_poll(void) {
    u64 irq;
    u32 n;
    u16 etype;
    u8 src_mac[6];
    if (!net_up) {
        return;
    }
    irq = cpu_irq_save();
    if (spin_test_and_set(&net_rx_busy)) { cpu_irq_restore(irq); return; }
    while (1) {
        u32 rslot = 0;
        u64 rva = virtio_net_rx_take(&rslot, &n);
        const u8 *fr;
        if (rva == 0) {
            break;
        }
        if (n < ETH_HDR) {
            virtio_net_rx_post_slot(rslot);
            continue;
        }
        fr = (const u8 *)rva;
        /* Protocol handlers read the driver buffer in place — the payload
         * copies that remain (socket queues) are the same as before. */
        mac_copy(src_mac, fr + 6);
        etype = get16(fr + 12);
        if (etype == ETH_TYPE_ARP) {
            handle_arp(fr + ETH_HDR, n - ETH_HDR);
        } else if (etype == ETH_TYPE_IP) {
            handle_ip(fr + ETH_HDR, n - ETH_HDR, src_mac);
        }
        raw_deliver(rslot, n);
    }
    spin_unlock(&net_rx_busy);
    cpu_irq_restore(irq);
}

static u32 resolve_mac(u32 ip, u8 *mac_out) {
    u32 spins;
    u32 i;
    if (ip == 0xFFFFFFFFu) {
        mac_set_bcast(mac_out);
        return 1;
    }
    /* No lease yet: only broadcast is resolvable without a gateway. */
    if (local_ip == 0) {
        return 0;
    }
    if ((ip & netmask) != (local_ip & netmask)) {
        ip = gateway_ip;
    }
    if (arp_lookup(ip, mac_out)) {
        return 1;
    }
    arp_send(ARP_OP_REQ, ip, 0);
    for (spins = 0; spins < 500000; spins++) {
        net_poll();
        if (arp_lookup(ip, mac_out)) {
            return 1;
        }
        for (i = 0; i < 20; i++) {
            (void)i;
        }
    }
    return 0;
}

/* ISR-safe: cache hit only (no ARP wait / net_poll). */
static u32 resolve_mac_cached(u32 ip, u8 *mac_out) {
    if ((ip & netmask) != (local_ip & netmask)) {
        ip = gateway_ip;
    }
    return arp_lookup(ip, mac_out);
}

static u32 udp_deliver_local(u16 sport, u32 dst_ip, u16 dport,
                             const u8 *payload, u16 plen) {
    u32 i;
    u32 hit = 0;
    for (i = 1; i < MAX_SOCKS; i++) {
        struct sock *sk = &socks[i];
        if (!sk->used || sk->type != SOCK_DGRAM || !sk->bound) {
            continue;
        }
        if (sk->local_port != dport) {
            continue;
        }
        if (sk->local_ip != 0 && sk->local_ip != dst_ip) {
            continue;
        }
        if (sk->connected && (sk->peer_ip != local_ip || sk->peer_port != sport)) {
            continue;
        }
        sock_enqueue(sk, local_ip, sport, payload, plen);
        hit = 1;
        break;
    }
    return hit;
}

static u32 udp_tx(u16 sport, u32 dst_ip, u16 dport,
                  const u8 *payload, u16 plen) {
    u8 udp[FRAME_MAX];
    u8 dst_mac[6];
    u32 i;
    if (UDP_HDR + plen > FRAME_MAX - ETH_HDR - IP_HDR) {
        return 0;
    }
    /* Loopback to our address / 127.0.0.1: never leave the host. */
    if (is_local_dst(dst_ip)) {
        return udp_deliver_local(sport, dst_ip, dport, payload, plen);
    }
    if (!resolve_mac(dst_ip, dst_mac)) {
        return 0;
    }
    put16(udp + 0, sport);
    put16(udp + 2, dport);
    put16(udp + 4, (u16)(UDP_HDR + plen));
    put16(udp + 6, 0);                 /* checksum optional for IPv4 */
    for (i = 0; i < plen; i++) {
        udp[UDP_HDR + i] = payload[i];
    }
    return ip_send(dst_ip, IP_PROTO_UDP, udp, UDP_HDR + plen, dst_mac);
}


/* ---------------- TCP ---------------- */

static u16 tcp_checksum(u32 src_ip, u32 dst_ip, const u8 *tcp, u32 tcp_len) {
    u32 sum = 0;
    u32 i;
    /* Pseudo-header */
    sum += (src_ip >> 16) & 0xFFFF;
    sum += src_ip & 0xFFFF;
    sum += (dst_ip >> 16) & 0xFFFF;
    sum += dst_ip & 0xFFFF;
    sum += IP_PROTO_TCP;
    sum += tcp_len;
    i = 0;
    while (i + 1 < tcp_len) {
        sum += ((u32)tcp[i] << 8) | (u32)tcp[i + 1];
        i += 2;
    }
    if (i < tcp_len) {
        sum += ((u32)tcp[i] << 8);
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (u16)(~sum);
}

/* Caller holds rx_lock; never acknowledge bytes that did not enter the ring. */
static u32 stream_push(struct sock *sk, const u8 *data, u16 plen) {
    u32 i;
    for (i = 0; i < plen; i++) {
        if (sk->s_count >= TCP_RX_CAP) {
            break;
        }
        sk->sbuf[sk->s_tail] = data[i];
        sk->s_tail++;
        if (sk->s_tail >= TCP_RX_CAP) {
            sk->s_tail = 0;
        }
        sk->s_count++;
    }
    return i;
}

static u32 stream_pop(struct sock *sk, u8 *dst, u32 want) {
    u64 irq = cpu_irq_save();
    u32 n = 0;
    spin_lock(&sk->rx_lock);
    while (n < want && sk->s_count > 0) {
        dst[n] = sk->sbuf[sk->s_head];
        sk->s_head++;
        if (sk->s_head >= TCP_RX_CAP) {
            sk->s_head = 0;
        }
        sk->s_count--;
        n++;
    }
    spin_unlock(&sk->rx_lock);
    cpu_irq_restore(irq);
    return n;
}

static void accept_enqueue(struct sock *listener, u32 child_slot) {
    if (listener->accept_count >= TCP_BACKLOG) {
        return;
    }
    listener->accept_q[listener->accept_tail] = child_slot;
    listener->accept_tail++;
    if (listener->accept_tail >= TCP_BACKLOG) {
        listener->accept_tail = 0;
    }
    listener->accept_count++;
    sock_wake(listener);
}

static u32 accept_dequeue(struct sock *listener) {
    u32 slot;
    if (listener->accept_count == 0) {
        return 0;
    }
    slot = listener->accept_q[listener->accept_head];
    listener->accept_head++;
    if (listener->accept_head >= TCP_BACKLOG) {
        listener->accept_head = 0;
    }
    listener->accept_count--;
    return slot;
}

static struct sock *tcp_find_sock(u32 src_ip, u16 sport, u32 dst_ip, u16 dport) {
    u32 i;
    struct sock *listen_sk = 0;
    for (i = 1; i < MAX_SOCKS; i++) {
        struct sock *sk = &socks[i];
        if (!sk->used || sk->type != SOCK_STREAM || !sk->bound) {
            continue;
        }
        if (sk->local_port != dport) {
            continue;
        }
        if (sk->local_ip != 0 && sk->local_ip != dst_ip) {
            continue;
        }
        if (sk->tcp_state == TCPS_LISTEN) {
            listen_sk = sk;
            continue;
        }
        if (sk->peer_ip == src_ip && sk->peer_port == sport) {
            return sk;
        }
    }
    return listen_sk;
}

/* Serial-number comparisons are valid within the bounded receive window. */
static u32 tcp_before(u32 a, u32 b) { return (int)(a - b) < 0; }

static void tcp_receive(struct sock *sk, u32 seq, const u8 *payload,
                        u16 plen, u8 flags) {
    u32 fin_seq = seq + plen;
    u32 skip;
    u32 accepted = 0;
    u32 wake = 0;
    u64 irq = cpu_irq_save();
    spin_lock(&sk->rx_lock);
    if (!sk->peer_fin) {
        /* A retransmission can overlap the bytes already cumulatively ACKed. */
        if (tcp_before(seq, sk->rcv_nxt)) {
            skip = sk->rcv_nxt - seq;
            if (skip > plen) skip = plen;
            payload += skip; plen = (u16)(plen - skip); seq += skip;
        }
        if (plen && seq == sk->rcv_nxt) {
            accepted = sk->shut_rd ? plen : stream_push(sk, payload, plen);
            sk->rcv_nxt += accepted;
            wake = accepted != 0;
        }
        /* FIN is after ALL preceding bytes, not after a truncated ring append. */
        if ((flags & TCPF_FIN) && fin_seq == sk->rcv_nxt) {
            sk->rcv_nxt++;
            sk->peer_fin = 1;
            if (sk->tcp_state == TCPS_ESTABLISHED) sk->tcp_state = TCPS_CLOSE_WAIT;
            else if (sk->tcp_state == TCPS_FIN_WAIT) sk->tcp_state = TCPS_CLOSED;
            wake = 1;
        }
    }
    spin_unlock(&sk->rx_lock);
    cpu_irq_restore(irq);
    if (wake) sock_wake(sk);
}

static void tcp_input(u32 src_ip, u32 dst_ip, const u8 *tcp, u32 len) {
    u16 sport;
    u16 dport;
    u32 seq;
    u32 ack;
    u8  doff;
    u8  flags;
    u16 plen;
    const u8 *payload;
    struct sock *sk;
    if (len < TCP_HDR) {
        return;
    }
    sport = get16(tcp + 0);
    dport = get16(tcp + 2);
    seq = get32(tcp + 4);
    ack = get32(tcp + 8);
    doff = (u8)((tcp[12] >> 4) * 4);
    if (doff < TCP_HDR || doff > len) {
        return;
    }
    flags = tcp[13];
    plen = (u16)(len - doff);
    payload = tcp + doff;

    sk = tcp_find_sock(src_ip, sport, dst_ip, dport);
    if (!sk) {
        if (flags & TCPF_SYN) {
            /* No listener: RST */
            tcp_tx_seg(dport, src_ip, sport, 0, seq + 1,
                       (u8)(TCPF_RST | TCPF_ACK), 0, 0);
        }
        return;
    }

    if (sk->tcp_state == TCPS_LISTEN) {
        struct sock *child;
        u32 cslot;
        if (!(flags & TCPF_SYN) || (flags & TCPF_ACK)) {
            return;
        }
        if (sk->accept_count >= TCP_BACKLOG) {
            return;
        }
        cslot = sock_alloc_slot();
        if (cslot == 0) {
            return;
        }
        child = &socks[cslot];
        child->type = SOCK_STREAM;
        child->bound = 1;
        child->local_ip = sk->local_ip;
        child->local_port = sk->local_port;
        child->peer_ip = src_ip;
        child->peer_port = sport;
        child->connected = 1;
        {
            u32 pi;
            child->listen_parent = 0;
            for (pi = 1; pi < MAX_SOCKS; pi++) {
                if (&socks[pi] == sk) {
                    child->listen_parent = pi;
                    break;
                }
            }
        }
        child->iss = 1000 + cslot * 97;
        child->snd_nxt = child->iss;
        child->snd_una = child->iss;
        child->irs = seq;
        child->rcv_nxt = seq + 1;
        child->peer_win = get16(tcp + 14);
        if (child->peer_win == 0) child->peer_win = TCP_RX_CAP;
        child->tcp_state = TCPS_SYN_RCVD;
        /* SYN consumes iss; peer's ACK must see snd_nxt == iss+1 even when
         * the SYN-ACK is delivered synchronously on loopback. */
        child->snd_nxt = child->iss + 1;
        tcp_arm_rexmit(child, child->iss, (u8)(TCPF_SYN | TCPF_ACK), 0, 0);
        tcp_tx_seg(child->local_port, src_ip, sport,
                   child->iss, child->rcv_nxt,
                   (u8)(TCPF_SYN | TCPF_ACK), 0, 0);
        return;
    }

    if (sk->tcp_state == TCPS_SYN_SENT) {
        if ((flags & (TCPF_SYN | TCPF_ACK)) == (TCPF_SYN | TCPF_ACK)) {
            sk->irs = seq;
            sk->rcv_nxt = seq + 1;
            sk->snd_una = ack;
            sk->snd_nxt = ack;
            sk->peer_win = get16(tcp + 14);
            if (sk->peer_win == 0) sk->peer_win = TCP_RX_CAP;
            sk->tcp_state = TCPS_ESTABLISHED;
            sk->connected = 1;
            tcp_clear_rexmit(sk);
            tcp_tx_seg(sk->local_port, src_ip, sport,
                       sk->snd_nxt, sk->rcv_nxt, TCPF_ACK, 0, 0);
            sock_wake(sk);
        } else if (flags & TCPF_RST) {
            sk->so_error = 111; /* ECONNREFUSED */
            sk->tcp_state = TCPS_CLOSED;
            tcp_clear_rexmit(sk);
            sock_wake(sk);
        }
        return;
    }

    if (sk->tcp_state == TCPS_SYN_RCVD) {
        if (flags & TCPF_RST) {
            sk->used = 0;
            return;
        }
        if ((flags & TCPF_ACK) && ack == sk->snd_nxt) {
            sk->tcp_state = TCPS_ESTABLISHED;
            sk->snd_una = ack;
            sk->peer_win = get16(tcp + 14);
            if (sk->peer_win == 0) sk->peer_win = TCP_RX_CAP;
            tcp_clear_rexmit(sk);
            if (sk->listen_parent > 0 && sk->listen_parent < MAX_SOCKS) {
                accept_enqueue(&socks[sk->listen_parent],
                               (u32)(sk - socks));
            }
            /* fall through to process any payload/FIN on same segment */
        } else {
            return;
        }
    }

    if (sk->tcp_state != TCPS_ESTABLISHED &&
        sk->tcp_state != TCPS_CLOSE_WAIT &&
        sk->tcp_state != TCPS_FIN_WAIT &&
        sk->tcp_state != TCPS_LAST_ACK) {
        return;
    }

    if (flags & TCPF_RST) {
        sk->so_error = 104; /* ECONNRESET */
        sk->tcp_state = TCPS_CLOSED;
        sk->peer_fin = 1;
        tcp_clear_rexmit(sk);
        sock_wake(sk);
        return;
    }

    if (flags & TCPF_ACK) {
        u32 win = get16(tcp + 14);
        u32 wake_tx = 0;
        u32 cleared = 0;
        u64 irq = cpu_irq_save();
        spin_lock(&sk->rx_lock);
        if (win != sk->peer_win) {
            if (sk->peer_win == 0 && win > 0) wake_tx = 1;
            sk->peer_win = win;
        }
        /* Cumulative ACK: anything below ack is covered. */
        if (!tcp_before(ack, sk->snd_una) && !tcp_before(sk->snd_nxt, ack)) {
            if (ack != sk->snd_una) {
                sk->snd_una = ack;
                wake_tx = 1;
            }
        }
        if (sk->snd_una == sk->snd_nxt) {
            cleared = 1;
        }
        spin_unlock(&sk->rx_lock);
        cpu_irq_restore(irq);
        if (cleared) {
            tcp_clear_rexmit(sk);
        }
        if (wake_tx) {
            sock_wake(sk);
        }
    }

    if (plen || (flags & TCPF_FIN)) {
        tcp_receive(sk, seq, payload, plen, flags);
        /* Also ACK duplicates/out-of-order packets and a full/zero window. */
        tcp_tx_seg(sk->local_port, src_ip, sport,
                   sk->snd_nxt, sk->rcv_nxt, TCPF_ACK, 0, 0);
    }

    if ((flags & TCPF_ACK) && sk->tcp_state == TCPS_LAST_ACK) {
        if (ack == sk->snd_nxt) {
            sk->tcp_state = TCPS_CLOSED;
            sock_wake(sk);
        }
    }
}

static u32 tcp_tx_seg_ex(u16 sport, u32 dst_ip, u16 dport,
                         u32 seq, u32 ack, u8 flags,
                         const u8 *payload, u16 plen, u32 allow_arp) {
    u8 seg[FRAME_MAX];
    u8 dst_mac[6];
    u32 i;
    u16 csum;
    u32 seglen = TCP_HDR + plen;

    if (seglen > FRAME_MAX - ETH_HDR - IP_HDR) {
        return 0;
    }
    for (i = 0; i < seglen; i++) {
        seg[i] = 0;
    }
    put16(seg + 0, sport);
    put16(seg + 2, dport);
    put32(seg + 4, seq);
    put32(seg + 8, ack);
    seg[12] = (u8)((TCP_HDR / 4) << 4);
    seg[13] = flags;
    {
        struct sock *sk = tcp_find_sock(dst_ip, dport,
                         dst_ip == LOOPBACK_IP ? LOOPBACK_IP : local_ip, sport);
        u32 window = TCP_RX_CAP;
        if (sk && sk->tcp_state != TCPS_LISTEN) {
            u64 irq = cpu_irq_save();
            spin_lock(&sk->rx_lock);
            window = sk->shut_rd ? TCP_RX_CAP : TCP_RX_CAP - sk->s_count;
            spin_unlock(&sk->rx_lock);
            cpu_irq_restore(irq);
        }
        put16(seg + 14, (u16)window);
    }
    put16(seg + 16, 0);               /* checksum filled below */
    for (i = 0; i < plen; i++) {
        seg[TCP_HDR + i] = payload[i];
    }

    /* Loopback: deliver without leaving the host. */
    if (is_local_dst(dst_ip)) {
        u32 src = (dst_ip == LOOPBACK_IP) ? LOOPBACK_IP : local_ip;
        csum = tcp_checksum(src, dst_ip, seg, seglen);
        put16(seg + 16, csum);
        tcp_input(src, dst_ip, seg, seglen);
        return 1;
    }
    if (allow_arp) {
        if (!resolve_mac(dst_ip, dst_mac)) {
            return 0;
        }
    } else if (!resolve_mac_cached(dst_ip, dst_mac)) {
        return 0;
    }
    csum = tcp_checksum(local_ip, dst_ip, seg, seglen);
    put16(seg + 16, csum);
    return ip_send(dst_ip, IP_PROTO_TCP, seg, seglen, dst_mac);
}

static u32 tcp_tx_seg(u16 sport, u32 dst_ip, u16 dport,
                      u32 seq, u32 ack, u8 flags,
                      const u8 *payload, u16 plen) {
    return tcp_tx_seg_ex(sport, dst_ip, dport, seq, ack, flags, payload, plen, 1);
}

static void handle_tcp(u32 src_ip, u32 dst_ip, const u8 *tcp, u32 len) {
    if (len < TCP_HDR || tcp_checksum(src_ip, dst_ip, tcp, len) != 0) return;
    tcp_input(src_ip, dst_ip, tcp, len);
}


/* Blocking ICMP echo to `dst_ip` (host order). Returns 1 on reply. */
u32 net_icmp_ping(u32 dst_ip, u32 timeout_iters) {
    u8 icmp[ICMP_HDR + PING_DATA_LEN];
    u8 dst_mac[6];
    u32 i;
    u16 csum;
    u32 spins;

    if (!net_up) {
        return 0;
    }
    /* Ping self / 127.0.0.1 without leaving the host. */
    if (is_local_dst(dst_ip)) {
        ping_id = (u16)(ping_id + 1);
        if (ping_id == 0) {
            ping_id = 1;
        }
        ping_seq = (u16)(ping_seq + 1);
        ping_target = dst_ip;
        ping_got_reply = 1;
        ping_waiting = 0;
        (void)timeout_iters;
        (void)dst_mac;
        return 1;
    }
    if (!resolve_mac(dst_ip, dst_mac)) {
        kprintf("[NET] ARP failed for %u.%u.%u.%u\n",
                (u64)((dst_ip >> 24) & 0xFF), (u64)((dst_ip >> 16) & 0xFF),
                (u64)((dst_ip >> 8) & 0xFF), (u64)(dst_ip & 0xFF));
        return 0;
    }

    ping_id = (u16)(ping_id + 1);
    if (ping_id == 0) {
        ping_id = 1;
    }
    ping_seq = (u16)(ping_seq + 1);
    ping_target = dst_ip;
    ping_got_reply = 0;
    ping_waiting = 1;

    for (i = 0; i < ICMP_HDR + PING_DATA_LEN; i++) {
        icmp[i] = 0;
    }
    icmp[0] = ICMP_ECHO_REQ;
    put16(icmp + 4, ping_id);
    put16(icmp + 6, ping_seq);
    for (i = 0; i < PING_DATA_LEN; i++) {
        icmp[ICMP_HDR + i] = (u8)(0x40 + i);
    }
    csum = checksum(icmp, ICMP_HDR + PING_DATA_LEN);
    put16(icmp + 2, csum);

    if (!ip_send(dst_ip, IP_PROTO_ICMP, icmp, ICMP_HDR + PING_DATA_LEN, dst_mac)) {
        ping_waiting = 0;
        return 0;
    }

    for (spins = 0; spins < timeout_iters; spins++) {
        net_poll();
        if (ping_got_reply) {
            return 1;
        }
    }
    ping_waiting = 0;
    return 0;
}

u32 net_present(void) {
    return net_up;
}

u32 net_local_ip(void) {
    return local_ip;
}

u32 net_dns_ip(void) {
    return dns_ip;
}

/* Parse a user sockaddr_in (16 bytes) into host-order ip + port. */
static u32 parse_sockaddr_in(u64 uaddr, u64 ulen, u32 *ip_out, u16 *port_out) {
    u64 as = sched_current_as_h();
    volatile u8 *p;
    u16 family;
    if (as == 0 || ulen < SOCKADDR_IN_LEN) {
        return 0;
    }
    if (!mem.as_user_range_ok(as, uaddr, SOCKADDR_IN_LEN)) {
        return 0;
    }
    p = (volatile u8 *)uaddr;
    family = (u16)p[0] | ((u16)p[1] << 8);
    if (family != AF_INET) {
        return 0;
    }
    *port_out = (u16)(((u16)p[2] << 8) | (u16)p[3]);
    *ip_out = ((u32)p[4] << 24) | ((u32)p[5] << 16) | ((u32)p[6] << 8) | (u32)p[7];
    return 1;
}

static u32 write_sockaddr_in(u64 uaddr, u64 ualen_ptr, u32 ip, u16 port) {
    u64 as = sched_current_as_h();
    volatile u8 *p;
    volatile u32 *alenp;
    u32 alen;
    u32 i;
    if (uaddr == 0) {
        return 1;                      /* caller does not want address */
    }
    if (as == 0 || ualen_ptr == 0) {
        return 0;
    }
    if (!mem.as_user_range_ok(as, ualen_ptr, 4)) {
        return 0;
    }
    alenp = (volatile u32 *)ualen_ptr;
    alen = *alenp;
    if (alen < SOCKADDR_IN_LEN) {
        return 0;
    }
    if (!mem.as_user_range_ok(as, uaddr, SOCKADDR_IN_LEN)) {
        return 0;
    }
    p = (volatile u8 *)uaddr;
    p[0] = (u8)(AF_INET & 0xFF);
    p[1] = (u8)((AF_INET >> 8) & 0xFF);
    p[2] = (u8)(port >> 8);
    p[3] = (u8)(port & 0xFF);
    p[4] = (u8)(ip >> 24);
    p[5] = (u8)(ip >> 16);
    p[6] = (u8)(ip >> 8);
    p[7] = (u8)(ip & 0xFF);
    for (i = 8; i < SOCKADDR_IN_LEN; i++) {
        p[i] = 0;
    }
    *alenp = SOCKADDR_IN_LEN;
    return 1;
}

u64 sys_socket(u64 domain, u64 type, u64 protocol) {
    u32 slot;
    u32 fd;
    u32 nb = (type & SOCK_NONBLOCK_F) != 0 ? 1u : 0u;
    u32 base_type = (u32)(type & ~(u64)(SOCK_NONBLOCK_F | SOCK_CLOEXEC_F));
    if (!net_up) {
        return (u64)(-1);
    }
    if (domain != AF_INET) {
        return (u64)(-1);
    }
    if (base_type != SOCK_DGRAM && base_type != SOCK_STREAM) {
        return (u64)(-1);
    }
    if (base_type == SOCK_DGRAM) {
        if (protocol != IPPROTO_IP && protocol != IPPROTO_UDP) {
            return (u64)(-1);
        }
    } else {
        if (protocol != IPPROTO_IP && protocol != IPPROTO_TCP) {
            return (u64)(-1);
        }
    }
    slot = sock_alloc_slot();
    if (slot == 0) {
        return (u64)(-1);
    }
    socks[slot].type = base_type;
    socks[slot].nonblock = nb;
    socks[slot].peer_win = TCP_RX_CAP;
    fd = sched_fd_alloc();
    if (fd == FD_BAD) {
        socks[slot].used = 0;
        return (u64)(-1);
    }
    sched_fd_set(fd, FH_SOCK_BASE | slot);
    return (u64)fd;
}

u64 sys_bind(u64 fd, u64 uaddr, u64 ulen) {
    u32 fh = sched_fd_get((u32)fd);
    struct sock *sk;
    u32 ip;
    u16 port;
    sk = sock_from_fh(fh);
    if (!sk) {
        return (u64)(-1);
    }
    if (sk->bound) {
        return (u64)(-1);
    }
    if (!parse_sockaddr_in(uaddr, ulen, &ip, &port)) {
        return (u64)(-1);
    }
    if (ip != 0 && ip != local_ip && ip != LOOPBACK_IP) {
        return (u64)(-1);
    }
    if (port == 0) {
        port = alloc_ephemeral();
        if (port == 0) {
            return (u64)(-1);
        }
    } else if (port_in_use(port, sock_slot(fh))) {
        return (u64)(-1);
    }
    sk->local_ip = ip;
    sk->local_port = port;
    sk->bound = 1;
    return 0;
}

u64 sys_connect(u64 fd, u64 uaddr, u64 ulen) {
    u32 fh = sched_fd_get((u32)fd);
    struct sock *sk;
    u32 ip;
    u16 port;
    sk = sock_from_fh(fh);
    if (!sk) {
        return (u64)(-1);
    }
    if (!parse_sockaddr_in(uaddr, ulen, &ip, &port)) {
        return (u64)(-1);
    }
    if (port == 0) {
        return (u64)(-1);
    }
    if (!sk->bound) {
        u16 eph = alloc_ephemeral();
        if (eph == 0) {
            return (u64)(-1);
        }
        sk->local_ip = 0;
        sk->local_port = eph;
        sk->bound = 1;
    }
    sk->peer_ip = ip;
    sk->peer_port = port;
    if (sk->type == SOCK_DGRAM) {
        sk->connected = 1;
        return 0;
    }
    /* TCP active open */
    if (sk->tcp_state != TCPS_CLOSED && sk->tcp_state != 0) {
        return (u64)(-1);
    }
    sk->iss = 5000 + sk->local_port;
    sk->snd_nxt = sk->iss;
    sk->snd_una = sk->iss;
    sk->peer_win = TCP_RX_CAP;
    sk->so_error = 0;
    sk->tcp_state = TCPS_SYN_SENT;
    if (!tcp_tx_seg(sk->local_port, ip, port, sk->iss, 0, TCPF_SYN, 0, 0)) {
        sk->tcp_state = TCPS_CLOSED;
        return (u64)(-1);
    }
    /* Note: on loopback, tcp_tx_seg may already have advanced to ESTABLISHED. */
    if (sk->tcp_state == TCPS_SYN_SENT) {
        sk->snd_nxt = sk->iss + 1;
        tcp_arm_rexmit(sk, sk->iss, TCPF_SYN, 0, 0);
        if (sk->nonblock) {
            return (u64)(-115); /* EINPROGRESS */
        }
    } else if (sk->tcp_state == TCPS_ESTABLISHED) {
        sk->connected = 1;
        return 0;
    } else {
        return (u64)(-1);
    }
    {
        u64 deadline = sched_clock_ticks() + 500; /* ~5s @ 100Hz */
        kmutex_lock(&sk->lock);
        for (;;) {
            cpu_cli();
            if (sk->tcp_state == TCPS_ESTABLISHED) {
                cpu_sti();
                sk->connected = 1;
                tcp_clear_rexmit(sk);
                kmutex_unlock(&sk->lock);
                return 0;
            }
            if (sk->tcp_state == TCPS_CLOSED || !sk->used) {
                cpu_sti();
                tcp_clear_rexmit(sk);
                kmutex_unlock(&sk->lock);
                return (u64)(-1);
            }
            cpu_sti();
            kmutex_unlock(&sk->lock);
            net_poll();
            kmutex_lock(&sk->lock);
            cpu_cli();
            if (sk->tcp_state == TCPS_ESTABLISHED) {
                cpu_sti();
                sk->connected = 1;
                tcp_clear_rexmit(sk);
                kmutex_unlock(&sk->lock);
                return 0;
            }
            if (sk->tcp_state == TCPS_CLOSED || !sk->used) {
                cpu_sti();
                tcp_clear_rexmit(sk);
                kmutex_unlock(&sk->lock);
                return (u64)(-1);
            }
            if (sched_clock_ticks() >= deadline) {
                cpu_sti();
                tcp_clear_rexmit(sk);
                sk->tcp_state = TCPS_CLOSED;
                kmutex_unlock(&sk->lock);
                return (u64)(-1);
            }
            wait_queue_sleep_unlock(&sk->wait, &sk->lock);
            if (sched_should_eintr()) {
                tcp_clear_rexmit(sk);
                sk->tcp_state = TCPS_CLOSED;
                kmutex_unlock(&sk->lock);
                return (u64)(-4);
            }
        }
    }
}

u64 sys_sendto(u64 fd, u64 ubuf, u64 len, u64 flags, u64 uaddr, u64 ulen) {
    u32 fh = sched_fd_get((u32)fd);
    struct sock *sk;
    u64 as = sched_current_as_h();
    u32 dst_ip;
    u16 dst_port;
    u8 kbuf[UDP_MAX_PAYLOAD];
    u32 i;
    u16 plen;
    (void)flags;
    sk = sock_from_fh(fh);
    if (!sk || as == 0) {
        return (u64)(-1);
    }
    if (sk->type == SOCK_STREAM) {
        u8 tbuf[TCP_MAX_PAYLOAD];
        u32 nb = (sk->nonblock || (flags & MSG_DONTWAIT_F) != 0) ? 1u : 0u;
        u32 avail = 0;
        if (sk->shut_wr) {
            return (u64)(-32); /* EPIPE */
        }
        if (len == 0) {
            return 0;
        }
        kmutex_lock(&sk->lock);
        for (;;) {
            net_poll();
            cpu_cli();
            spin_lock(&sk->rx_lock);
            if (sk->tcp_state != TCPS_ESTABLISHED && sk->tcp_state != TCPS_CLOSE_WAIT) {
                spin_unlock(&sk->rx_lock);
                cpu_sti();
                kmutex_unlock(&sk->lock);
                return (u64)(-1);
            }
            if (sk->snd_nxt == sk->snd_una && sk->peer_win > 0) {
                avail = sk->peer_win;
                spin_unlock(&sk->rx_lock);
                cpu_sti();
                break;
            }
            if (nb) {
                spin_unlock(&sk->rx_lock);
                cpu_sti();
                kmutex_unlock(&sk->lock);
                return (u64)(-11); /* EAGAIN */
            }
            wait_queue_sleep_unlock_spin(&sk->wait, &sk->lock, &sk->rx_lock);
            if (sched_should_eintr()) {
                kmutex_unlock(&sk->lock);
                return (u64)(-4);
            }
        }
        if (len > TCP_MAX_PAYLOAD) {
            len = TCP_MAX_PAYLOAD;
        }
        if (len > avail) {
            len = avail;
        }
        plen = (u16)len;
        if (!mem.as_user_range_ok(as, ubuf, plen)) {
            kmutex_unlock(&sk->lock);
            return (u64)(-14);
        }
        {
            volatile u8 *u = (volatile u8 *)ubuf;
            for (i = 0; i < plen; i++) {
                tbuf[i] = u[i];
            }
        }
        {
            u32 seq = sk->snd_nxt;
            tcp_arm_rexmit(sk, seq, (u8)(TCPF_PSH | TCPF_ACK), tbuf, plen);
            sk->snd_nxt += plen;
            if (!tcp_tx_seg(sk->local_port, sk->peer_ip, sk->peer_port,
                            seq, sk->rcv_nxt,
                            (u8)(TCPF_PSH | TCPF_ACK), tbuf, plen)) {
                tcp_clear_rexmit(sk);
                sk->tcp_state = TCPS_CLOSED;
                sk->peer_fin = 1;
                kmutex_unlock(&sk->lock);
                sock_wake(sk);
                return (u64)(-1);
            }
        }
        kmutex_unlock(&sk->lock);
        return (u64)plen;
    }
    if (sk->type != SOCK_DGRAM) {
        return (u64)(-1);
    }
    if (len > UDP_MAX_PAYLOAD) return (u64)(-90); /* EMSGSIZE: datagrams are atomic. */
    plen = (u16)len;
    if (uaddr != 0) {
        if (!parse_sockaddr_in(uaddr, ulen, &dst_ip, &dst_port)) {
            return (u64)(-1);
        }
    } else if (sk->connected) {
        dst_ip = sk->peer_ip;
        dst_port = sk->peer_port;
    } else {
        return (u64)(-1);
    }
    if (dst_port == 0) {
        return (u64)(-1);
    }
    if (!sk->bound) {
        u16 eph = alloc_ephemeral();
        if (eph == 0) {
            return (u64)(-1);
        }
        sk->local_ip = 0;
        sk->local_port = eph;
        sk->bound = 1;
    }
    if (plen > 0) {
        if (!mem.as_user_range_ok(as, ubuf, plen)) {
            return (u64)(-1);
        }
        {
            volatile u8 *u = (volatile u8 *)ubuf;
            for (i = 0; i < plen; i++) {
                kbuf[i] = u[i];
            }
        }
    }
    if (!udp_tx(sk->local_port, dst_ip, dst_port, kbuf, plen)) {
        return (u64)(-1);
    }
    return (u64)plen;
}

u64 sys_recvfrom(u64 fd, u64 ubuf, u64 len, u64 flags, u64 uaddr, u64 ualen) {
    u32 fh = sched_fd_get((u32)fd);
    struct sock *sk;
    u64 as = sched_current_as_h();
    struct udp_pkt *pkt;
    u32 i;
    u16 n;
    u32 src_ip;
    u16 src_port;
    (void)flags;
    sk = sock_from_fh(fh);
    if (!sk || as == 0) {
        return (u64)(-1);
    }
    if (sk->type == SOCK_STREAM) {
        u8 tbuf[TCP_MAX_PAYLOAD];
        u32 got;
        if (!sk->bound) {
            return (u64)(-1);
        }
        if (len == 0) return 0;
        if (len > TCP_MAX_PAYLOAD) len = TCP_MAX_PAYLOAD;
        /* A bad destination must not consume/ACK-discard queued bytes. */
        if (!mem.as_user_range_ok(as, ubuf, len)) return (u64)(-1);
        kmutex_lock(&sk->lock);
        for (;;) {
            net_poll();
            cpu_cli();
            spin_lock(&sk->rx_lock);
            if (sk->s_count > 0) {
                spin_unlock(&sk->rx_lock); cpu_sti(); break;
            }
            if (sk->peer_fin || sk->tcp_state == TCPS_CLOSED || !sk->used) {
                spin_unlock(&sk->rx_lock); cpu_sti();
                kmutex_unlock(&sk->lock);
                return sk->used ? 0 : (u64)(-1);
            }
            if (sk->nonblock || (flags & MSG_DONTWAIT_F) != 0) {
                spin_unlock(&sk->rx_lock); cpu_sti();
                kmutex_unlock(&sk->lock);
                return (u64)(-11); /* EAGAIN */
            }
            /* Same condition lock as the IRQ producer: no SMP check-to-sleep
             * hole. The scheduler helper atomically arms wait and drops it. */
            wait_queue_sleep_unlock_spin(&sk->wait, &sk->lock, &sk->rx_lock);
            if (sched_should_eintr()) {
                kmutex_unlock(&sk->lock); return (u64)(-4);
            }
        }
        if (uaddr && !write_sockaddr_in(uaddr, ualen, sk->peer_ip, sk->peer_port)) {
            kmutex_unlock(&sk->lock); return (u64)(-1);
        }
        got = stream_pop(sk, tbuf, (u32)len);
        if (got) tcp_tx_seg(sk->local_port, sk->peer_ip, sk->peer_port,
                           sk->snd_nxt, sk->rcv_nxt, TCPF_ACK, 0, 0);
        src_ip = sk->peer_ip;
        src_port = sk->peer_port;
        kmutex_unlock(&sk->lock);
        if (got > 0) {
            if (!mem.as_user_range_ok(as, ubuf, got)) {
                return (u64)(-1);
            }
            {
                volatile u8 *u = (volatile u8 *)ubuf;
                for (i = 0; i < got; i++) {
                    u[i] = tbuf[i];
                }
            }
        }
        if (uaddr != 0) {
            if (!write_sockaddr_in(uaddr, ualen, src_ip, src_port)) {
                return (u64)(-1);
            }
        }
        return (u64)got;
    }
    if (sk->type != SOCK_DGRAM || !sk->bound) {
        return (u64)(-1);
    }
    kmutex_lock(&sk->lock);
    for (;;) {
        cpu_cli();
        if (sk->rx_count > 0) {
            cpu_sti();
            break;
        }
        if (!sk->used) {
            cpu_sti();
            kmutex_unlock(&sk->lock);
            return (u64)(-1);
        }
        cpu_sti();
        kmutex_unlock(&sk->lock);
        net_poll();
        kmutex_lock(&sk->lock);
        cpu_cli();
        if (sk->rx_count > 0) {
            cpu_sti();
            break;
        }
        if (!sk->used) {
            cpu_sti();
            kmutex_unlock(&sk->lock);
            return (u64)(-1);
        }
        /* Empty under CLI then atomic unlock+sleep (tty/pipe pattern). */
        wait_queue_sleep_unlock(&sk->wait, &sk->lock);
        if (sched_should_eintr()) {
            kmutex_unlock(&sk->lock);
            return (u64)(-4);
        }
    }
    pkt = &sk->rxq[sk->rx_head];
    n = pkt->len;
    if (len < n) {
        n = (u16)len;
    }
    src_ip = pkt->src_ip;
    src_port = pkt->src_port;
    if (n > 0) {
        /* Copy out under the sock lock into a stack temp via direct user
         * write after unlock would race dequeue; hold metadata, copy now. */
        if (!mem.as_user_range_ok(as, ubuf, n)) {
            kmutex_unlock(&sk->lock);
            return (u64)(-1);
        }
        {
            volatile u8 *u = (volatile u8 *)ubuf;
            for (i = 0; i < n; i++) {
                u[i] = pkt->data[i];
            }
        }
    }
    sk->rx_head++;
    if (sk->rx_head >= SOCK_RXQ) {
        sk->rx_head = 0;
    }
    sk->rx_count--;
    kmutex_unlock(&sk->lock);
    if (uaddr != 0) {
        if (!write_sockaddr_in(uaddr, ualen, src_ip, src_port)) {
            return (u64)(-1);
        }
    }
    return (u64)n;
}


u64 sys_listen(u64 fd, u64 backlog) {
    u32 fh = sched_fd_get((u32)fd);
    struct sock *sk = sock_from_fh(fh);
    (void)backlog;
    if (!sk || sk->type != SOCK_STREAM || !sk->bound) {
        return (u64)(-1);
    }
    sk->tcp_state = TCPS_LISTEN;
    sk->accept_head = 0;
    sk->accept_tail = 0;
    sk->accept_count = 0;
    return 0;
}

u64 sys_accept(u64 fd, u64 uaddr, u64 ualen) {
    u32 fh = sched_fd_get((u32)fd);
    struct sock *sk = sock_from_fh(fh);
    u32 child_slot;
    u32 nfd;
    u32 peer_ip;
    u16 peer_port;
    if (!sk || sk->type != SOCK_STREAM || sk->tcp_state != TCPS_LISTEN) {
        return (u64)(-1);
    }
    kmutex_lock(&sk->lock);
    for (;;) {
        cpu_cli();
        if (sk->accept_count > 0) {
            cpu_sti();
            break;
        }
        if (!sk->used) {
            cpu_sti();
            kmutex_unlock(&sk->lock);
            return (u64)(-1);
        }
        cpu_sti();
        kmutex_unlock(&sk->lock);
        net_poll();
        kmutex_lock(&sk->lock);
        cpu_cli();
        if (sk->accept_count > 0) {
            cpu_sti();
            break;
        }
        if (!sk->used) {
            cpu_sti();
            kmutex_unlock(&sk->lock);
            return (u64)(-1);
        }
        if (sk->nonblock) {
            cpu_sti();
            kmutex_unlock(&sk->lock);
            return (u64)(-11); /* EAGAIN */
        }
        wait_queue_sleep_unlock(&sk->wait, &sk->lock);
        if (sched_should_eintr()) {
            kmutex_unlock(&sk->lock);
            return (u64)(-4);
        }
    }
    child_slot = accept_dequeue(sk);
    kmutex_unlock(&sk->lock);
    if (child_slot == 0 || !socks[child_slot].used) {
        return (u64)(-1);
    }
    peer_ip = socks[child_slot].peer_ip;
    peer_port = socks[child_slot].peer_port;
    nfd = sched_fd_alloc();
    if (nfd == FD_BAD) {
        socks[child_slot].used = 0;
        return (u64)(-1);
    }
    sched_fd_set(nfd, FH_SOCK_BASE | child_slot);
    if (uaddr != 0) {
        if (!write_sockaddr_in(uaddr, ualen, peer_ip, peer_port)) {
            /* still return the fd; address copy is best-effort */
        }
    }
    return (u64)nfd;
}

/* shutdown(fd, how): half-close TCP or mute UDP RX/TX. */
u64 sys_shutdown(u64 fd, u64 how) {
    u32 fh = sched_fd_get((u32)fd);
    struct sock *sk = sock_from_fh(fh);
    if (!sk) {
        return (u64)(-1);
    }
    if (how > SHUT_RDWR) {
        return (u64)(-1);
    }
    if (how == SHUT_RD || how == SHUT_RDWR) {
        sk->shut_rd = 1;
        sk->rx_count = 0;
        sk->rx_head = 0;
        sk->rx_tail = 0;
        sk->s_count = 0;
        sk->s_head = 0;
        sk->s_tail = 0;
        sk->peer_fin = 1;
    }
    if (how == SHUT_WR || how == SHUT_RDWR) {
        sk->shut_wr = 1;
        if (sk->type == SOCK_STREAM) {
            if (sk->tcp_state == TCPS_ESTABLISHED) {
                tcp_tx_seg(sk->local_port, sk->peer_ip, sk->peer_port,
                           sk->snd_nxt, sk->rcv_nxt,
                           (u8)(TCPF_FIN | TCPF_ACK), 0, 0);
                sk->snd_nxt++;
                sk->tcp_state = TCPS_FIN_WAIT;
            } else if (sk->tcp_state == TCPS_CLOSE_WAIT) {
                tcp_tx_seg(sk->local_port, sk->peer_ip, sk->peer_port,
                           sk->snd_nxt, sk->rcv_nxt,
                           (u8)(TCPF_FIN | TCPF_ACK), 0, 0);
                sk->snd_nxt++;
                sk->tcp_state = TCPS_LAST_ACK;
            }
        }
    }
    return 0;
}

u64 sys_getsockname(u64 fd, u64 uaddr, u64 ualen) {
    u32 fh = sched_fd_get((u32)fd);
    struct sock *sk = sock_from_fh(fh);
    u32 ip;
    if (!sk || !sk->bound) {
        return (u64)(-1);
    }
    ip = sk->local_ip;
    if (ip == 0) {
        ip = local_ip;
    }
    if (!write_sockaddr_in(uaddr, ualen, ip, sk->local_port)) {
        return (u64)(-1);
    }
    return 0;
}

u64 sys_getpeername(u64 fd, u64 uaddr, u64 ualen) {
    u32 fh = sched_fd_get((u32)fd);
    struct sock *sk = sock_from_fh(fh);
    if (!sk || !sk->connected) {
        return (u64)(-1);
    }
    if (!write_sockaddr_in(uaddr, ualen, sk->peer_ip, sk->peer_port)) {
        return (u64)(-1);
    }
    return 0;
}

enum {
    SOL_SOCKET_N   = 1,
    SO_REUSEADDR_N = 2,
    SO_TYPE_N      = 3,
    SO_ERROR_N     = 4,
    SO_RCVBUF_N    = 8,
    SO_SNDBUF_N    = 7
};

u32 sock_get_nonblock(u32 fh) {
    struct sock *sk = sock_from_fh(fh);
    return sk ? sk->nonblock : 0u;
}

u32 sock_set_nonblock(u32 fh, u32 nb) {
    struct sock *sk = sock_from_fh(fh);
    if (!sk) return 0u;
    sk->nonblock = nb ? 1u : 0u;
    return 1u;
}

u32 sock_can_read(u32 fh) {
    struct sock *sk = sock_from_fh(fh);
    if (!sk) {
        return 0;
    }
    if (sk->shut_rd) {
        return 1; /* EOF readable */
    }
    if (sk->type == SOCK_STREAM) {
        if (sk->tcp_state == TCPS_LISTEN) {
            return sk->accept_count > 0;
        }
        if (sk->s_count > 0 || sk->peer_fin || sk->tcp_state == TCPS_CLOSED) {
            return 1;
        }
        return 0;
    }
    return sk->rx_count > 0;
}

u32 sock_can_write(u32 fh) {
    struct sock *sk = sock_from_fh(fh);
    if (!sk) {
        return 0;
    }
    if (sk->shut_wr) {
        return 0;
    }
    if (sk->type == SOCK_STREAM) {
        if (sk->tcp_state == TCPS_SYN_SENT || sk->tcp_state == TCPS_LISTEN) {
            return 0;
        }
        if (sk->tcp_state == TCPS_CLOSED) {
            return (sk->so_error != 0 || sk->peer_fin) ? 1u : 0u;
        }
        if (sk->tcp_state == TCPS_ESTABLISHED || sk->tcp_state == TCPS_CLOSE_WAIT) {
            return (sk->snd_nxt == sk->snd_una && sk->peer_win > 0) ? 1u : 0u;
        }
        return 0;
    }
    return sk->bound || sk->connected;
}

u32 sock_poll_events(u32 fh) {
    struct sock *sk = sock_from_fh(fh);
    u32 mask = 0;
    if (!sk) {
        return 0x0010u; /* EPOLLHUP */
    }
    if (sock_can_read(fh))  mask |= 0x0001u; /* EPOLLIN */
    if (sock_can_write(fh)) mask |= 0x0004u; /* EPOLLOUT */
    if (sk->type == SOCK_STREAM && sk->tcp_state != TCPS_LISTEN) {
        if (sk->so_error != 0) {
            mask |= 0x0008u; /* EPOLLERR */
        }
        if (sk->peer_fin || sk->tcp_state == TCPS_CLOSE_WAIT
            || sk->tcp_state == TCPS_LAST_ACK
            || (sk->tcp_state == TCPS_CLOSED && sk->connected)) {
            mask |= 0x2000u; /* EPOLLRDHUP */
        }
        if (sk->tcp_state == TCPS_CLOSED
            && (sk->peer_fin || sk->shut_wr || sk->so_error != 0)) {
            mask |= 0x0010u; /* EPOLLHUP */
        }
    }
    return mask;
}

/* setsockopt(2): SOL_SOCKET / SO_REUSEADDR (+ a few query-friendly no-ops). */
u64 sys_setsockopt(u64 fd, u64 level, u64 optname, u64 optval, u64 optlen) {
    u64 as = sched_current_as_h();
    u32 fh = sched_fd_get((u32)fd);
    struct sock *sk = sock_from_fh(fh);
    u32 val = 0;
    if (!sk || as == 0) {
        return (u64)(-1);
    }
    if (level != SOL_SOCKET_N) {
        return (u64)(-1);
    }
    if (optname == SO_REUSEADDR_N) {
        if (optlen < 4 || optval == 0) {
            return (u64)(-1);
        }
        if (!mem.as_user_range_ok(as, optval, 4)) {
            return (u64)(-1);
        }
        val = *(volatile u32 *)optval;
        sk->reuseaddr = val ? 1u : 0u;
        return 0;
    }
    /* Accept-and-ignore common libc probes. */
    if (optname == SO_RCVBUF_N || optname == SO_SNDBUF_N) {
        return 0;
    }
    return (u64)(-1);
}

u64 sys_getsockopt(u64 fd, u64 level, u64 optname, u64 optval, u64 optlen_u) {
    u64 as = sched_current_as_h();
    u32 fh = sched_fd_get((u32)fd);
    struct sock *sk = sock_from_fh(fh);
    u32 val = 0;
    u32 len = 4;
    if (!sk || as == 0 || optval == 0 || optlen_u == 0) {
        return (u64)(-1);
    }
    if (level != SOL_SOCKET_N) {
        return (u64)(-1);
    }
    if (!mem.as_user_range_ok(as, optlen_u, 4)) {
        return (u64)(-1);
    }
    len = *(volatile u32 *)optlen_u;
    if (len < 4) {
        return (u64)(-1);
    }
    if (!mem.as_user_range_ok(as, optval, 4)) {
        return (u64)(-1);
    }
    if (optname == SO_REUSEADDR_N) {
        val = sk->reuseaddr;
    } else if (optname == SO_TYPE_N) {
        val = sk->type;
    } else if (optname == SO_ERROR_N) {
        val = sk->so_error;
        sk->so_error = 0;
    } else if (optname == SO_RCVBUF_N) {
        val = sk->type == SOCK_STREAM ? TCP_RX_CAP : UDP_MAX_PAYLOAD;
    } else if (optname == SO_SNDBUF_N) {
        val = 4096;
    } else {
        return (u64)(-1);
    }
    *(volatile u32 *)optval = val;
    *(volatile u32 *)optlen_u = 4;
    return 0;
}

/* Self-test hooks: block on sock wait_queue until a datagram is injected. */
u32 sock_selftest_alloc(void) {
    u32 s = sock_alloc_slot();
    if (s == 0) {
        return 0;
    }
    socks[s].type = SOCK_DGRAM;
    socks[s].local_ip = 0;
    socks[s].local_port = 65000;
    socks[s].bound = 1;
    return s;
}

void sock_selftest_wait_rx(u32 slot) {
    struct sock *sk;
    if (slot == 0 || slot >= MAX_SOCKS) {
        return;
    }
    sk = &socks[slot];
    if (!sk->used) {
        return;
    }
    kmutex_lock(&sk->lock);
    cpu_cli();
    for (;;) {
        if (sk->rx_count > 0 || !sk->used) {
            cpu_sti();
            kmutex_unlock(&sk->lock);
            return;
        }
        wait_queue_sleep_unlock(&sk->wait, &sk->lock);
        cpu_cli();
    }
}

void sock_selftest_inject(u32 slot) {
    u8 b[1];
    if (slot == 0 || slot >= MAX_SOCKS || !socks[slot].used) {
        return;
    }
    b[0] = (u8)('S');
    sock_enqueue(&socks[slot], LOOPBACK_IP, 1, b, 1);
}

void sock_selftest_free(u32 slot) {
    if (slot == 0 || slot >= MAX_SOCKS) {
        return;
    }
    socks[slot].used = 0;
    socks[slot].refs = 0;
    socks[slot].rx_count = 0;
    sock_wake(&socks[slot]);
}

void net_udp_selftest(void) {
    u32 a;
    u32 b;
    u8 payload[8];
    u32 i;
    if (!net_up) {
        return;
    }
    a = sock_alloc_slot();
    b = sock_alloc_slot();
    if (a == 0 || b == 0) {
        kprintf("      [FAIL] UDP selftest: no socket slots\n");
        if (a) {
            socks[a].used = 0;
        }
        if (b) {
            socks[b].used = 0;
        }
        return;
    }
    socks[a].type = SOCK_DGRAM;
    socks[a].local_ip = 0;
    socks[a].local_port = 7;
    socks[a].bound = 1;
    socks[b].type = SOCK_DGRAM;
    socks[b].local_ip = 0;
    socks[b].local_port = alloc_ephemeral();
    socks[b].bound = 1;
    for (i = 0; i < 8; i++) {
        payload[i] = (u8)('A' + i);
    }
    if (!udp_tx(socks[b].local_port, local_ip, 7, payload, 8)) {
        kprintf("      [FAIL] UDP selftest: loopback send\n");
    } else if (socks[a].rx_count == 0) {
        kprintf("      [FAIL] UDP selftest: no loopback delivery\n");
    } else {
        struct udp_pkt *pkt = &socks[a].rxq[socks[a].rx_head];
        u32 ok = (pkt->len == 8);
        for (i = 0; ok && i < 8; i++) {
            if (pkt->data[i] != payload[i]) {
                ok = 0;
            }
        }
        if (ok && pkt->src_port == socks[b].local_port) {
            kprintf("      [PASS] UDP loopback (bind/sendto/recv path)\n");
        } else {
            kprintf("      [FAIL] UDP selftest: payload mismatch\n");
        }
    }
    socks[a].used = 0;
    socks[b].used = 0;
}

void net_tcp_selftest(void) {
    u32 listen_s;
    u32 client_s;
    u32 child_s;
    u8 payload[4];
    u8 got[4];
    u32 i;
    u32 ok;

    if (!net_up) {
        return;
    }
    listen_s = sock_alloc_slot();
    client_s = sock_alloc_slot();
    if (listen_s == 0 || client_s == 0) {
        kprintf("      [FAIL] TCP selftest: no socket slots\n");
        if (listen_s) socks[listen_s].used = 0;
        if (client_s) socks[client_s].used = 0;
        return;
    }
    socks[listen_s].type = SOCK_STREAM;
    socks[listen_s].local_ip = 0;
    socks[listen_s].local_port = 9;
    socks[listen_s].bound = 1;
    socks[listen_s].tcp_state = TCPS_LISTEN;

    socks[client_s].type = SOCK_STREAM;
    socks[client_s].local_ip = 0;
    socks[client_s].local_port = alloc_ephemeral();
    socks[client_s].bound = 1;
    socks[client_s].peer_ip = local_ip;
    socks[client_s].peer_port = 9;
    socks[client_s].iss = 9000;
    socks[client_s].snd_nxt = 9000;
    socks[client_s].snd_una = 9000;
    socks[client_s].tcp_state = TCPS_SYN_SENT;
    if (!tcp_tx_seg(socks[client_s].local_port, local_ip, 9,
                    socks[client_s].iss, 0, TCPF_SYN, 0, 0)) {
        kprintf("      [FAIL] TCP selftest: SYN send\n");
        socks[listen_s].used = 0;
        socks[client_s].used = 0;
        return;
    }
    socks[client_s].snd_nxt = socks[client_s].iss + 1;

    if (socks[client_s].tcp_state != TCPS_ESTABLISHED) {
        kprintf("      [FAIL] TCP selftest: client not established (state=%u)\n",
                (u64)socks[client_s].tcp_state);
        socks[listen_s].used = 0;
        socks[client_s].used = 0;
        return;
    }
    if (socks[listen_s].accept_count == 0) {
        kprintf("      [FAIL] TCP selftest: no accepted child\n");
        socks[listen_s].used = 0;
        socks[client_s].used = 0;
        return;
    }
    child_s = accept_dequeue(&socks[listen_s]);
    if (child_s == 0 || socks[child_s].tcp_state != TCPS_ESTABLISHED) {
        kprintf("      [FAIL] TCP selftest: child not established\n");
        socks[listen_s].used = 0;
        socks[client_s].used = 0;
        if (child_s) socks[child_s].used = 0;
        return;
    }
    payload[0] = 'T'; payload[1] = 'C'; payload[2] = 'P'; payload[3] = '!';
    if (!tcp_tx_seg(socks[client_s].local_port, local_ip,
                    socks[child_s].local_port,
                    socks[client_s].snd_nxt, socks[client_s].rcv_nxt,
                    (u8)(TCPF_PSH | TCPF_ACK), payload, 4)) {
        kprintf("      [FAIL] TCP selftest: data send\n");
    } else {
        socks[client_s].snd_nxt += 4;
    }
    ok = (socks[child_s].s_count >= 4);
    if (ok) {
        stream_pop(&socks[child_s], got, 4);
        for (i = 0; i < 4; i++) {
            if (got[i] != payload[i]) ok = 0;
        }
    }
    if (ok) {
        kprintf("      [PASS] TCP handshake + stream loopback\n");
    } else {
        kprintf("      [FAIL] TCP selftest: payload mismatch (count=%u)\n",
                (u64)socks[child_s].s_count);
    }
    socks[listen_s].used = 0;
    socks[client_s].used = 0;
    socks[child_s].used = 0;
}

/* Minimal DHCP client for QEMU user-net. Falls back to static lease. */
static u32 dhcp_build_discover(u8 *bootp, u32 xid) {
    u32 i;
    for (i = 0; i < 300; i++) bootp[i] = 0;
    bootp[0] = 1;                              /* BOOTREQUEST */
    bootp[1] = 1;                              /* Ethernet */
    bootp[2] = 6;                              /* hlen */
    put32(bootp + 4, xid);
    put16(bootp + 10, 0x8000);                 /* broadcast flag */
    mac_copy(bootp + 28, local_mac);
    bootp[236] = 0x63; bootp[237] = 0x82;
    bootp[238] = 0x53; bootp[239] = 0x63;
    bootp[240] = 53; bootp[241] = 1; bootp[242] = 1; /* DISCOVER */
    bootp[243] = 55; bootp[244] = 5;                 /* param list */
    bootp[245] = 1; bootp[246] = 3; bootp[247] = 6; bootp[248] = 15;
    bootp[249] = 51;                                 /* lease time */
    bootp[250] = 0xFF;
    return 251;
}

static u32 dhcp_build_request(u8 *bootp, u32 xid, u32 req_ip, u32 srv_ip) {
    u32 i;
    for (i = 0; i < 300; i++) bootp[i] = 0;
    bootp[0] = 1;
    bootp[1] = 1;
    bootp[2] = 6;
    put32(bootp + 4, xid);
    put16(bootp + 10, 0x8000);
    mac_copy(bootp + 28, local_mac);
    bootp[236] = 0x63; bootp[237] = 0x82;
    bootp[238] = 0x53; bootp[239] = 0x63;
    bootp[240] = 53; bootp[241] = 1; bootp[242] = 3; /* REQUEST */
    bootp[243] = 50; bootp[244] = 4; put32(bootp + 245, req_ip);
    bootp[249] = 54; bootp[250] = 4; put32(bootp + 251, srv_ip);
    bootp[255] = 55; bootp[256] = 5;
    bootp[257] = 1; bootp[258] = 3; bootp[259] = 6; bootp[260] = 15;
    bootp[261] = 51;
    bootp[262] = 0xFF;
    return 263;
}

/* Renew/rebind REQUEST: ciaddr set, broadcast flag clear for renew. */
static u32 dhcp_build_renew(u8 *bootp, u32 xid, u32 ciaddr, u32 srv_ip, u32 rebind) {
    u32 i;
    for (i = 0; i < 300; i++) bootp[i] = 0;
    bootp[0] = 1;
    bootp[1] = 1;
    bootp[2] = 6;
    put32(bootp + 4, xid);
    if (rebind) put16(bootp + 10, 0x8000);
    put32(bootp + 12, ciaddr);                     /* ciaddr */
    mac_copy(bootp + 28, local_mac);
    bootp[236] = 0x63; bootp[237] = 0x82;
    bootp[238] = 0x53; bootp[239] = 0x63;
    bootp[240] = 53; bootp[241] = 1; bootp[242] = 3; /* REQUEST */
    i = 243;
    if (srv_ip != 0 && !rebind) {
        bootp[i++] = 54; bootp[i++] = 4; put32(bootp + i, srv_ip); i += 4;
    }
    bootp[i++] = 55; bootp[i++] = 5;
    bootp[i++] = 1; bootp[i++] = 3; bootp[i++] = 6; bootp[i++] = 15;
    bootp[i++] = 51;
    bootp[i++] = 0xFF;
    return i;
}

/* Send UDP from src_ip (may be 0) to dst, bypassing socket table. */
static u32 dhcp_udp_xmit(u32 src_ip, u16 sport, u32 dst_ip, u16 dport,
                         const u8 *payload, u16 plen) {
    u8 udp[FRAME_MAX];
    u8 dst_mac[6];
    u32 i;
    u32 saved = local_ip;
    if (UDP_HDR + plen > FRAME_MAX - ETH_HDR - IP_HDR) return 0;
    mac_set_bcast(dst_mac);
    put16(udp + 0, sport);
    put16(udp + 2, dport);
    put16(udp + 4, (u16)(UDP_HDR + plen));
    put16(udp + 6, 0);
    for (i = 0; i < plen; i++) udp[UDP_HDR + i] = payload[i];
    local_ip = src_ip;                         /* ip_send source */
    i = ip_send(dst_ip, IP_PROTO_UDP, udp, UDP_HDR + plen, dst_mac);
    local_ip = saved;
    return i;
}

static void dhcp_timer_tick(void) {
    u8 bootp[300];
    u32 blen;
    u32 now;
    if (!net_up || dhcp_state == 0) return;
    now = (u32)sched_clock_ticks();
    if (dhcp_state == 1 && now >= dhcp_t1_tick) {
        dhcp_state = 2;
        dhcp_pending = 1;
        dhcp_got_ack = 0;
        dhcp_next_xmit_tick = now;
        kprintf("[NET] DHCP T1 reached; renewing lease\n");
    }
    if (dhcp_state == 2 && now >= dhcp_t2_tick) {
        dhcp_state = 3;
        dhcp_got_ack = 0;
        dhcp_next_xmit_tick = now;
        kprintf("[NET] DHCP T2 reached; rebinding\n");
    }
    if ((dhcp_state == 2 || dhcp_state == 3) && now >= dhcp_exp_tick) {
        dhcp_state = 0;
        dhcp_pending = 0;
        kprintf("[NET] DHCP lease expired\n");
        dhcp_apply_static_fallback();
        return;
    }
    if (dhcp_state != 2 && dhcp_state != 3) return;
    if (dhcp_next_xmit_tick != 0 && now < dhcp_next_xmit_tick) return;
    blen = dhcp_build_renew(bootp, dhcp_xid, local_ip, dhcp_server_ip,
                            dhcp_state == 3 ? 1u : 0u);
    if (dhcp_state == 2 && dhcp_server_ip != 0) {
        dhcp_udp_xmit(local_ip, 68, dhcp_server_ip, 67, bootp, (u16)blen);
    } else {
        dhcp_udp_xmit(local_ip, 68, 0xFFFFFFFFu, 67, bootp, (u16)blen);
    }
    dhcp_next_xmit_tick = now + 500;
}

static void dhcp_apply_static_fallback(void) {
    local_ip = 0x0A00020Fu;
    netmask = 0xFFFFFF00u;
    gateway_ip = 0x0A000202u;
    dns_ip = 0x0A000202u;
    dhcp_state = 0;
    dhcp_pending = 0;
    kprintf("[NET] DHCP timeout; static fallback 10.0.2.15/24 gw/dns 10.0.2.2\n");
}

static void dhcp_run(void) {
    u8 bootp[300];
    u32 blen;
    u32 spins;
    u32 tries;
    dhcp_pending = 1;
    dhcp_state = 0;
    dhcp_xid = 0xFACE0001u ^ (u32)sched_clock_ticks();
    if (dhcp_xid == 0) dhcp_xid = 0xFACE0001u;
    dhcp_got_offer = 0;
    dhcp_got_ack = 0;
    dhcp_offer_ip = 0;
    dhcp_server_ip = 0;
    dhcp_offer_lease = 0;
    local_ip = 0;
    netmask = 0xFFFFFF00u;
    gateway_ip = 0;
    dns_ip = 0x0A000202u;

    for (tries = 0; tries < 3 && !dhcp_got_offer; tries++) {
        blen = dhcp_build_discover(bootp, dhcp_xid);
        dhcp_udp_xmit(0, 68, 0xFFFFFFFFu, 67, bootp, (u16)blen);
        for (spins = 0; spins < 800000 && !dhcp_got_offer; spins++) {
            net_poll();
        }
    }
    if (!dhcp_got_offer || dhcp_offer_ip == 0) {
        dhcp_pending = 0;
        dhcp_apply_static_fallback();
        return;
    }
    if (dhcp_server_ip == 0) dhcp_server_ip = gateway_ip ? gateway_ip : 0x0A000202u;

    for (tries = 0; tries < 3 && !dhcp_got_ack; tries++) {
        blen = dhcp_build_request(bootp, dhcp_xid, dhcp_offer_ip, dhcp_server_ip);
        dhcp_udp_xmit(0, 68, 0xFFFFFFFFu, 67, bootp, (u16)blen);
        for (spins = 0; spins < 800000 && !dhcp_got_ack; spins++) {
            net_poll();
        }
    }
    dhcp_pending = 0;
    if (!dhcp_got_ack) {
        dhcp_state = 0;
        dhcp_apply_static_fallback();
        return;
    }
    dhcp_apply_ack();
    kprintf("[NET] DHCP lease ip=%u.%u.%u.%u mask=%u.%u.%u.%u gw=%u.%u.%u.%u dns=%u.%u.%u.%u\n",
            (u64)((local_ip >> 24) & 0xFF), (u64)((local_ip >> 16) & 0xFF),
            (u64)((local_ip >> 8) & 0xFF), (u64)(local_ip & 0xFF),
            (u64)((netmask >> 24) & 0xFF), (u64)((netmask >> 16) & 0xFF),
            (u64)((netmask >> 8) & 0xFF), (u64)(netmask & 0xFF),
            (u64)((gateway_ip >> 24) & 0xFF), (u64)((gateway_ip >> 16) & 0xFF),
            (u64)((gateway_ip >> 8) & 0xFF), (u64)(gateway_ip & 0xFF),
            (u64)((dns_ip >> 24) & 0xFF), (u64)((dns_ip >> 16) & 0xFF),
            (u64)((dns_ip >> 8) & 0xFF), (u64)(dns_ip & 0xFF));
}

void net_selftest(void) {
    u32 ok;
    if (!net_up) {
        return;
    }
    kprintf("[NET] ICMP echo -> 10.0.2.2 (QEMU user gateway)...\n");
    ok = net_icmp_ping(gateway_ip, 2000000);
    if (ok) {
        kprintf("      [PASS] ICMP echo reply from gateway\n");
    } else {
        kprintf("      [FAIL] no ICMP echo reply (is virtio-net + user netdev attached?)\n");
    }
    net_udp_selftest();
    net_tcp_selftest();
    virtio_net_msix_selftest();
}

void net_init(void) {
    u32 i;
    net_up = 0;
    local_ip = 0;
    netmask = 0xFFFFFF00u;
    gateway_ip = 0x0A000202u;
    dns_ip = 0x0A000202u;
    dhcp_pending = 0;
    dhcp_state = 0;
    dhcp_offer_lease = 0;
    dhcp_t1_tick = 0;
    dhcp_t2_tick = 0;
    dhcp_exp_tick = 0;
    dhcp_next_xmit_tick = 0;
    ping_id = 1;
    ping_seq = 0;
    ping_waiting = 0;
    ping_got_reply = 0;
    next_eph = EPHEMERAL_BASE;
    for (i = 0; i < ARP_CACHE; i++) {
        arp_tab[i].used = 0;
    }
    for (i = 0; i < MAX_SOCKS; i++) {
        socks[i].used = 0;
    }

    virtio_net_init();
    if (!virtio_net_present()) {
        return;
    }
    virtio_net_mac(local_mac);
    net_up = 1;                        /* enable RX before DHCP polls */
    dhcp_run();
    kprintf("[NET] up: ip=%u.%u.%u.%u/%u gw=%u.%u.%u.%u mac=%x:%x:%x:%x:%x:%x\n",
            (u64)((local_ip >> 24) & 0xFF), (u64)((local_ip >> 16) & 0xFF),
            (u64)((local_ip >> 8) & 0xFF), (u64)(local_ip & 0xFF),
            (u64)24,
            (u64)((gateway_ip >> 24) & 0xFF), (u64)((gateway_ip >> 16) & 0xFF),
            (u64)((gateway_ip >> 8) & 0xFF), (u64)(gateway_ip & 0xFF),
            (u64)local_mac[0], (u64)local_mac[1], (u64)local_mac[2],
            (u64)local_mac[3], (u64)local_mac[4], (u64)local_mac[5]);
}

/* Syscall wrapper: host-order IPv4, 0 on reply, -1 on failure. */
u64 sys_ping(u64 ip) {
    if (!net_up) {
        return (u64)(-1);
    }
    if (net_icmp_ping((u32)ip, 2000000)) {
        return 0;
    }
    return (u64)(-1);
}
