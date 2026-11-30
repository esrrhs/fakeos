#!/usr/bin/env python3
"""Host fixture for the VirtIO-facing network stack.

Compiles the kernel functions that build and accept DHCP, ARP, UDP and TCP
and checks their bytes: lease messages, ARP request/reply, UDP payload
integrity when the receive queue is full, TCP handshake/data/FIN, receive
backpressure, and retransmission of the unacknowledged payload.
"""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
NET = (ROOT / "kernel" / "net.c").read_text()


def extract(text, sig):
    start = 0
    while True:
        at = text.find(sig, start)
        if at < 0:
            raise SystemExit("missing " + sig)
        brace = text.find("{", at)
        semi = text.find(";", at)
        if semi != -1 and semi < brace:
            start = semi + 1
            continue
        depth = 0
        i = brace
        while i < len(text):
            depth += (text[i] == "{") - (text[i] == "}")
            i += 1
            if depth == 0:
                return text[at:i]
        raise SystemExit("unclosed " + sig)


def main():
    head = NET[NET.index("enum {") : NET.index("static struct sock socks[MAX_SOCKS];")
               + len("static struct sock socks[MAX_SOCKS];")]
    sigs = [
        "static void mac_copy(",
        "static void mac_set_bcast(",
        "static void put16(",
        "static void put32(",
        "static u16 get16(",
        "static u32 get32(",
        "static u16 checksum(",
        "static void mem_zero(",
        "static void arp_learn(",
        "static u32 arp_lookup(",
        "static u32 eth_send(",
        "static u32 arp_send(",
        "static void handle_arp(",
        "static u32 ip_send(",
        "static void dhcp_parse_options(",
        "static void dhcp_arm_lease_timers(",
        "static void dhcp_apply_ack(",
        "static void dhcp_handle_bootp(",
        "static void dhcp_apply_static_fallback(",
        "static void sock_enqueue(",
        "static void handle_udp(",
        "static u32 dhcp_build_discover(",
        "static u32 dhcp_build_request(",
        "static u32 dhcp_build_renew(",
        "static u32 dhcp_udp_xmit(",
        "static void dhcp_timer_tick(",
        "static void sock_locks_init(",
        "static u32 sock_alloc_slot(",
        "static void accept_enqueue(",
        "static struct sock *tcp_find_sock(",
        "static u32 tcp_before(",
        "static u32 stream_push(",
        "static u32 stream_pop(",
        "static void tcp_receive(",
        "static void tcp_arm_rexmit(",
        "static void tcp_clear_rexmit(",
        "static void tcp_input(",
        "void net_tcp_timer(",
    ]
    funcs = "\n".join(extract(NET, s) for s in sigs)
    src = r'''package test;
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long u64;
struct kmutex { u32 locked, owner; };
struct wait_queue_head { u32 pad; };
void kprintf(const char *f, ...) { (void)f; }
void kmutex_init(struct kmutex *m) { (void)m; }
void wait_queue_init(struct wait_queue_head *w) { (void)w; }
void select_kick(void) {}
static u64 fake_ticks;
u64 sched_clock_ticks(void) { return fake_ticks; }
static int irq = 1;
u64 cpu_irq_save(void) { u64 f = (u64)irq; irq = 0; return f; }
void cpu_irq_restore(u64 f) { irq = (int)f; }
void spin_lock(volatile u32 *p) { *p = 1; }
void spin_unlock(volatile u32 *p) { *p = 0; }
u32 spin_test_and_set(volatile u32 *p) { u32 o = *p; *p = 1; return o; }
static u32 wakes;
void sock_wake(struct sock *s) { (void)s; wakes++; }
static u8 last_tx[1514];
static u32 last_tx_len, tx_count;
u32 virtio_net_tx(const void *frame, u32 len) {
    u32 i; const u8 *p = (const u8 *)frame;
    if (len > 1514) len = 1514;
    for (i = 0; i < len; i++) last_tx[i] = p[i];
    last_tx_len = len; tx_count++;
    return 1;
}
static u8 last_seg[1400];
static u32 last_seglen, last_seq, last_flags, seg_count;
static u32 tcp_tx_seg_ex(u16 sport, u32 dst_ip, u16 dport, u32 seq, u32 ack,
                         u8 flags, const u8 *payload, u16 plen, u32 allow_arp) {
    u32 i;
    (void)sport; (void)dst_ip; (void)dport; (void)ack; (void)allow_arp;
    last_seq = seq; last_flags = flags; last_seglen = plen; seg_count++;
    for (i = 0; i < plen && i < 1400; i++) last_seg[i] = payload ? payload[i] : 0;
    return 1;
}
static u32 tcp_tx_seg(u16 sport, u32 dst_ip, u16 dport, u32 seq, u32 ack,
                      u8 flags, const u8 *payload, u16 plen) {
    return tcp_tx_seg_ex(sport, dst_ip, dport, seq, ack, flags, payload, plen, 1);
}
''' + head + "\n" + funcs + r'''
static u32 be32(const u8 *p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}
static int mac_is(const u8 *p, u8 a, u8 b, u8 c, u8 d, u8 e, u8 f) {
    return p[0]==a && p[1]==b && p[2]==c && p[3]==d && p[4]==e && p[5]==f;
}
static void zero_sock(struct sock *s) {
    u8 *p = (u8 *)s; u32 i;
    for (i = 0; i < sizeof(*s); i++) p[i] = 0;
}
int main(void) {
    u8 bootp[300], reply[320], udp[64], payload[32], out[32], mac[6];
    u8 tcp[40];
    u32 n, i, before;
    struct sock *sk;
    local_mac[0]=2; local_mac[1]=3; local_mac[2]=4;
    local_mac[3]=5; local_mac[4]=6; local_mac[5]=7;
    local_ip = 0;

    n = dhcp_build_discover(bootp, 0xFACE0001u);
    if (n < 251 || bootp[0] != 1 || bootp[1] != 1 || bootp[2] != 6) return 1;
    if (be32(bootp+4) != 0xFACE0001u || bootp[10] != 0x80) return 2;
    if (!mac_is(bootp+28, 2,3,4,5,6,7)) return 3;
    if (bootp[236]!=0x63 || bootp[237]!=0x82 || bootp[238]!=0x53 || bootp[239]!=0x63) return 4;
    if (bootp[240]!=53 || bootp[242]!=1 || bootp[250]!=0xFF) return 5;

    n = dhcp_build_request(bootp, 0xFACE0001u, 0x0A00020Fu, 0x0A000202u);
    if (bootp[242] != 3 || be32(bootp+245) != 0x0A00020Fu || be32(bootp+251) != 0x0A000202u) return 6;

    n = dhcp_build_renew(bootp, 0x1111u, 0x0A00020Fu, 0x0A000202u, 0);
    if (be32(bootp+12) != 0x0A00020Fu || bootp[10] != 0 || bootp[242] != 3) return 7;
    n = dhcp_build_renew(bootp, 0x1111u, 0x0A00020Fu, 0x0A000202u, 1);
    if (bootp[10] != 0x80) return 8;

    for (i = 0; i < 320; i++) reply[i] = 0;
    reply[0] = 2;
    reply[4] = 0xFA; reply[5] = 0xCE; reply[6] = 0x00; reply[7] = 0x01;
    reply[16] = 10; reply[17] = 0; reply[18] = 2; reply[19] = 15;
    reply[236]=0x63; reply[237]=0x82; reply[238]=0x53; reply[239]=0x63;
    reply[240]=53; reply[241]=1; reply[242]=2;
    reply[243]=1; reply[244]=4; reply[245]=255; reply[246]=255; reply[247]=255; reply[248]=0;
    reply[249]=3; reply[250]=4; reply[251]=10; reply[252]=0; reply[253]=2; reply[254]=2;
    reply[255]=6; reply[256]=4; reply[257]=10; reply[258]=0; reply[259]=2; reply[260]=3;
    reply[261]=54; reply[262]=4; reply[263]=10; reply[264]=0; reply[265]=2; reply[266]=2;
    reply[267]=51; reply[268]=4; reply[269]=0; reply[270]=0; reply[271]=0x0E; reply[272]=0x10;
    reply[273]=0xFF;
    dhcp_pending = 1; dhcp_xid = 0xFACE0001u; dhcp_state = 0;
    dhcp_handle_bootp(0x0A000202u, reply, 274);
    if (!dhcp_got_offer || dhcp_offer_ip != 0x0A00020Fu) return 9;
    if (dhcp_offer_mask != 0xFFFFFF00u || dhcp_offer_gw != 0x0A000202u) return 10;
    if (dhcp_offer_dns != 0x0A000203u || dhcp_server_ip != 0x0A000202u) return 11;
    if (dhcp_offer_lease != 3600u) return 12;
    reply[242] = 5;
    dhcp_state = 2;
    dhcp_handle_bootp(0x0A000202u, reply, 274);
    if (!dhcp_got_ack || local_ip != 0x0A00020Fu || dhcp_state != 1) return 13;
    if (dns_ip != 0x0A000203u || gateway_ip != 0x0A000202u) return 14;

    tx_count = 0;
    if (!arp_send(1, 0x0A000202u, 0)) return 15;
    if (last_tx_len < 42 || last_tx[12] != 8 || last_tx[13] != 6) return 16;
    if (get16(last_tx+14+6) != 1 || !mac_is(last_tx+14+8, 2,3,4,5,6,7)) return 17;
    if (be32(last_tx+14+14) != local_ip || be32(last_tx+14+24) != 0x0A000202u) return 18;
    if (!mac_is(last_tx, 255,255,255,255,255,255)) return 19;
    mac[0]=0x0A; mac[1]=0x0B; mac[2]=0x0C; mac[3]=0x0D; mac[4]=0x0E; mac[5]=0x0F;
    for (i = 0; i < 28; i++) udp[i] = 0;
    put16(udp, 1); put16(udp+2, 0x0800); udp[4]=6; udp[5]=4; put16(udp+6, 1);
    for (i = 0; i < 6; i++) udp[8+i] = mac[i];
    udp[14]=10; udp[15]=0; udp[16]=2; udp[17]=2;
    udp[24]=10; udp[25]=0; udp[26]=2; udp[27]=15;
    before = tx_count;
    handle_arp(udp, 28);
    if (tx_count != before + 1 || get16(last_tx+14+6) != 2) return 20;
    if (!arp_lookup(0x0A000202u, mac) || !mac_is(mac, 0x0A,0x0B,0x0C,0x0D,0x0E,0x0F)) return 21;

    sk = &socks[1];
    zero_sock(sk);
    sk->used = 1; sk->type = SOCK_DGRAM; sk->bound = 1; sk->local_port = 9;
    for (i = 0; i < 32; i++) payload[i] = (u8)(0x40 + i);
    put16(udp, 4000); put16(udp+2, 9); put16(udp+4, 8+32); put16(udp+6, 0);
    for (i = 0; i < 32; i++) udp[8+i] = payload[i];
    handle_udp(0x0A000202u, local_ip, udp, 40);
    if (sk->rx_count != 1 || sk->rxq[0].len != 32) return 22;
    for (i = 0; i < 32; i++) if (sk->rxq[0].data[i] != payload[i]) return 23;
    for (n = 0; n < SOCK_RXQ + 1; n++) {
        payload[0] = (u8)n;
        udp[8] = (u8)n;
        handle_udp(0x0A000202u, local_ip, udp, 40);
    }
    if (sk->rx_count != SOCK_RXQ) return 24;
    if (sk->rxq[sk->rx_head].data[0] != 1) return 25;
    if (sk->rxq[(sk->rx_tail + SOCK_RXQ - 1) % SOCK_RXQ].data[0] != SOCK_RXQ) return 26;

    zero_sock(&socks[1]);
    socks[1].used = 1; socks[1].type = SOCK_STREAM; socks[1].bound = 1;
    socks[1].local_port = 80; socks[1].tcp_state = TCPS_LISTEN;
    socks[1].accept_count = TCP_BACKLOG;
    for (i = 0; i < 40; i++) tcp[i] = 0;
    put16(tcp, 1234); put16(tcp+2, 80); put32(tcp+4, 50); tcp[12] = 0x50; tcp[13] = TCPF_SYN;
    before = seg_count;
    tcp_input(0x0A000202u, local_ip, tcp, 20);
    if (seg_count != before || socks[2].used) return 27;
    socks[1].accept_count = 0;
    tcp_input(0x0A000202u, local_ip, tcp, 20);
    sk = &socks[2];
    if (!sk->used || sk->tcp_state != TCPS_SYN_RCVD || sk->rcv_nxt != 51) return 28;
    if (sk->rexmit_flags != (TCPF_SYN|TCPF_ACK) || !sk->rexmit_due) return 29;
    tcp[13] = TCPF_ACK; put32(tcp+4, 51); put32(tcp+8, sk->snd_nxt);
    tcp_input(0x0A000202u, local_ip, tcp, 20);
    if (sk->tcp_state != TCPS_ESTABLISHED || sk->rexmit_due) return 30;
    if (socks[1].accept_count != 1) return 31;
    for (i = 0; i < 16; i++) payload[i] = (u8)(0xA0 + i);
    tcp[13] = TCPF_ACK | TCPF_PSH; put32(tcp+4, sk->rcv_nxt);
    for (i = 0; i < 16; i++) tcp[20+i] = payload[i];
    tcp_input(0x0A000202u, local_ip, tcp, 36);
    if (sk->s_count != 16 || sk->rcv_nxt != 67) return 32;
    n = stream_pop(sk, out, 16);
    if (n != 16) return 33;
    for (i = 0; i < 16; i++) if (out[i] != payload[i]) return 34;
    sk->s_count = TCP_RX_CAP;
    tcp[13] = TCPF_ACK | TCPF_PSH; put32(tcp+4, sk->rcv_nxt);
    tcp_input(0x0A000202u, local_ip, tcp, 36);
    if (sk->s_count != TCP_RX_CAP || sk->rcv_nxt != 67) return 35;
    sk->s_count = 0;
    tcp[13] = TCPF_ACK | TCPF_FIN; put32(tcp+4, sk->rcv_nxt);
    tcp_input(0x0A000202u, local_ip, tcp, 20);
    if (sk->tcp_state != TCPS_CLOSE_WAIT || !sk->peer_fin || sk->rcv_nxt != 68) return 36;

    for (i = 0; i < 8; i++) payload[i] = (u8)(0x10 + i);
    sk->tcp_state = TCPS_ESTABLISHED; sk->peer_ip = 0x0A000202u; sk->peer_port = 1234;
    fake_ticks = 1000;
    tcp_arm_rexmit(sk, 80, TCPF_ACK|TCPF_PSH, payload, 8);
    fake_ticks = 1049;
    seg_count = 0; net_up = 1; dhcp_state = 0;
    net_tcp_timer();
    if (seg_count != 0) return 37;
    fake_ticks = 1050;
    net_tcp_timer();
    if (seg_count != 1 || last_seq != 80 || last_seglen != 8) return 38;
    for (i = 0; i < 8; i++) if (last_seg[i] != payload[i]) return 39;
    if ((last_flags & (TCPF_ACK|TCPF_PSH)) != (TCPF_ACK|TCPF_PSH)) return 40;
    return 0;
}
'''
    fcc = os.environ.get("FCC", "/tmp/fakecc-p1-build/fakecc")
    rt = os.environ.get("FAKECC_RT", str(ROOT.parent / "fakecc" / "runtime"))
    with tempfile.TemporaryDirectory(prefix="fakeos-virtio-host-") as d:
        path = Path(d) / "host.c"
        exe = Path(d) / "host"
        path.write_text(src)
        cmd = [fcc, "-O0", str(path), "-o", str(exe)]
        proc = subprocess.run(cmd, cwd=str(ROOT), env=dict(os.environ, FAKECC_RT=rt,
                                                           FAKECC_RTCACHE="0"))
        if proc.returncode != 0:
            return proc.returncode
        proc = subprocess.run([str(exe)])
        if proc.returncode != 0:
            print("fixture exit", proc.returncode, file=sys.stderr)
            return proc.returncode
    print("PASS: DHCP discover/request/renew/offer/ack bytes, ARP request/reply, "
          "UDP payload under queue backpressure, TCP handshake/data/FIN, "
          "receive-window backpressure, and retransmission of the same bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
