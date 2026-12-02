/* net.c — minimal ARP + IPv4 + ICMP + UDP stack (Phase 7 inc.2/3).
 *
 * Sits on the e1000 driver's raw frame send/recv. The RX task polls
 * the ring and dispatches here:
 *  - ARP requests for our address get a reply; every ARP packet and
 *    every IPv4 packet's sender teaches the ARP cache.
 *  - ICMP echo requests get echo replies; echo replies are matched
 *    against the one outstanding ping (net_ping_send) for RTT.
 *  - UDP datagrams to port 7 are echoed back (payload unchanged).
 *  - Anything else is logged to serial like the inc.1 raw build did.
 * One outstanding ping at a time; the shell is the only client.
 */
#include "net.h"
#include "../sys/kmem.h"
#include "e1000.h"
#include "../arch/port_io.h"
#include "../arch/timer.h"
#include "../proc/sched.h"

static uint8_t our_ip[4]   = {192, 168, 77, 2};   /* static default; DHCP can rebind */
static uint8_t our_mask[4] = {255, 255, 255, 0};
static uint8_t our_gw[4]   = {0, 0, 0, 0};
static uint8_t our_dns[4]  = {0, 0, 0, 0};

static uint32_t stat_arp_rx = 0, stat_arp_tx = 0;
static uint32_t stat_icmp_rx = 0, stat_icmp_tx = 0;
static uint32_t stat_udp_rx = 0, stat_udp_tx = 0;
static uint32_t stat_bad_cksum = 0;   /* Phase 11: dropped on checksum */
static uint32_t stat_frag_drop = 0;   /* Phase 21 inc.4: refused fragments */
static uint16_t ip_id_counter = 1;

/* Outstanding ping state (written by the pinging task, completed by
 * the RX task when the echo reply lands). */
static volatile int      ping_pending = 0;
static volatile int      ping_received = 0;
static uint16_t          ping_seq = 0;
static uint32_t          ping_sent_tick = 0;
static volatile uint32_t ping_recv_tick = 0;
#define PING_ID 0x4D59   /* "MY" */

/* ---- byte order helpers ---- */
static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}
static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16)
         | ((uint32_t)p[2] << 8) | p[3];
}
static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}
static int ip_eq(const uint8_t *a, const uint8_t *b)
{
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3];
}
static void ip_copy(uint8_t *d, const uint8_t *s)
{
    d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3];
}
static void mac_copy(uint8_t *d, const uint8_t *s)
{
    for (int i = 0; i < 6; i++) d[i] = s[i];
}

static uint16_t cksum(const uint8_t *p, uint32_t n)
{
    uint32_t sum = 0;
    while (n >= 2) {
        sum += ((uint32_t)p[0] << 8) | p[1];
        p += 2;
        n -= 2;
    }
    if (n)
        sum += ((uint32_t)p[0] << 8);
    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)~sum;
}

static uint16_t l4_cksum(const uint8_t *src, const uint8_t *dst,
                         uint8_t proto, const uint8_t *seg, uint32_t len);

/* ---- tiny serial logger (COM1), same idiom as e1000.c ---- */
static void nputc(char c)
{
    while (!(inb(0x3FD) & 0x20)) { }
    outb(0x3F8, (uint8_t)c);
}
static void nputs(const char *s) { while (*s) nputc(*s++); }
static void nputu(uint32_t v)
{
    char b[12]; int i = 0;
    if (!v) { nputc('0'); return; }
    while (v) { b[i++] = (char)('0' + (v % 10)); v /= 10; }
    while (i) nputc(b[--i]);
}
static void nputhex(uint32_t v, int digits)
{
    static const char h[] = "0123456789abcdef";
    for (int i = digits - 1; i >= 0; i--)
        nputc(h[(v >> (i * 4)) & 0xF]);
}
static void nputip(const uint8_t *ip)
{
    for (int i = 0; i < 4; i++) {
        if (i) nputc('.');
        nputu(ip[i]);
    }
}

static void log_frame(const uint8_t *f, uint16_t len)
{
    nputs("[net] rx len=");
    nputu(len);
    if (len >= 14) {
        nputs(" type=0x");
        nputhex(be16(f + 12), 4);
        nputs(" data=\"");
        uint16_t n = len - 14;
        if (n > 48) n = 48;
        for (uint16_t i = 0; i < n; i++) {
            uint8_t c = f[14 + i];
            nputc((c >= 32 && c < 127) ? (char)c : '.');
        }
        nputc('"');
    }
    nputs("\r\n");
}

/* ---- ARP cache (8 entries, round-robin replacement) ---- */
#define ARP_CACHE_N 8
/* Phase 21 inc.3: entries age out. An entry whose
 * age (wrap-safe unsigned subtraction on the
 * 100 Hz tick) exceeds ARP_TTL_TICKS is treated
 * as a miss by net_arp_lookup, so resolution
 * re-ARPs through the existing resolve_mac path.
 * Only arp_learn stamps/refreshes - a lookup hit
 * must NOT refresh, or a one-way sender would
 * keep a stale mapping alive forever. 3000 ticks
 * = 30 s: a peer that talks back refreshes its
 * entry on every accepted inbound frame, so a
 * live conversation never expires; a silently
 * moved peer is re-resolved within 30 s. */
#define ARP_TTL_TICKS 3000
static struct { uint8_t ip[4]; uint8_t mac[6]; uint8_t valid; uint32_t stamp; } arp_cache[ARP_CACHE_N];
static uint32_t arp_cache_next = 0;

static void arp_learn(const uint8_t *ip, const uint8_t *mac)
{
    for (int i = 0; i < ARP_CACHE_N; i++) {
        if (arp_cache[i].valid && ip_eq(arp_cache[i].ip, ip)) {
            mac_copy(arp_cache[i].mac, mac);
            arp_cache[i].stamp = timer_ticks();
            return;
        }
    }
    uint32_t slot = arp_cache_next;
    arp_cache_next = (arp_cache_next + 1) % ARP_CACHE_N;
    ip_copy(arp_cache[slot].ip, ip);
    mac_copy(arp_cache[slot].mac, mac);
    arp_cache[slot].stamp = timer_ticks();
    arp_cache[slot].valid = 1;
}

int net_arp_lookup(const uint8_t ip[4], uint8_t mac_out[6])
{
    for (int i = 0; i < ARP_CACHE_N; i++) {
        if (arp_cache[i].valid && ip_eq(arp_cache[i].ip, ip)) {
            /* Expired entries are misses (Phase 21
             * inc.3). Deliberately NO stamp write
             * here: lookup never refreshes. */
            if ((uint32_t)timer_ticks() - arp_cache[i].stamp > ARP_TTL_TICKS)
                return 0;
            mac_copy(mac_out, arp_cache[i].mac);
            return 1;
        }
    }
    return 0;
}

/* Build + send an ARP packet (op 1 = request broadcast, 2 = reply). */
static void arp_send(uint16_t op, const uint8_t *dst_mac,
                     const uint8_t *target_mac, const uint8_t *target_ip)
{
    uint8_t f[60];
    uint8_t our_mac[6];
    e1000_mac_addr(our_mac);
    for (int i = 0; i < 60; i++) f[i] = 0;
    mac_copy(f, dst_mac);
    mac_copy(f + 6, our_mac);
    put_be16(f + 12, 0x0806);
    uint8_t *a = f + 14;
    put_be16(a + 0, 1);          /* Ethernet */
    put_be16(a + 2, 0x0800);     /* IPv4 */
    a[4] = 6;
    a[5] = 4;
    put_be16(a + 6, op);
    mac_copy(a + 8, our_mac);
    ip_copy(a + 14, our_ip);
    mac_copy(a + 18, target_mac);
    ip_copy(a + 24, target_ip);
    if (e1000_send(f, 60) == 0)
        stat_arp_tx++;
}

void net_arp_request(const uint8_t ip[4])
{
    static const uint8_t bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    static const uint8_t zero[6] = {0, 0, 0, 0, 0, 0};
    arp_send(1, bcast, zero, ip);
}

static void arp_input(const uint8_t *f, uint16_t len)
{
    if (len < 14 + 28)
        return;
    const uint8_t *a = f + 14;
    if (be16(a + 0) != 1 || be16(a + 2) != 0x0800 || a[4] != 6 || a[5] != 4)
        return;
    stat_arp_rx++;
    uint16_t op = be16(a + 6);
    const uint8_t *sha = a + 8, *spa = a + 14, *tpa = a + 24;
    arp_learn(spa, sha);
    if (op == 1 && ip_eq(tpa, our_ip)) {
        arp_send(2, sha, sha, spa);
        nputs("[net] arp reply to ");
        nputip(spa);
        nputs("\r\n");
    }
}

/* ---- IPv4 send path (shared by ICMP + UDP) ---- */
static int send_ipv4_from(const uint8_t *src_ip, const uint8_t *dst_mac,
                          const uint8_t *dst_ip, uint8_t proto,
                          const uint8_t *payload, uint16_t plen)
{
    static uint8_t f[2048];
    if (14 + 20 + plen > (int)sizeof(f))
        return -1;
    uint8_t our_mac[6];
    e1000_mac_addr(our_mac);
    mac_copy(f, dst_mac);
    mac_copy(f + 6, our_mac);
    put_be16(f + 12, 0x0800);
    uint8_t *ip = f + 14;
    ip[0] = 0x45;
    ip[1] = 0;
    put_be16(ip + 2, (uint16_t)(20 + plen));
    put_be16(ip + 4, ip_id_counter++);
    put_be16(ip + 6, 0);
    ip[8] = 64;
    ip[9] = proto;
    ip[10] = 0; ip[11] = 0;
    ip_copy(ip + 12, src_ip);
    ip_copy(ip + 16, dst_ip);
    put_be16(ip + 10, cksum(ip, 20));
    kmemcpy(ip + 20, payload, plen);
    uint16_t frame_len = (uint16_t)(14 + 20 + plen);
    if (frame_len < 60)
        frame_len = 60;
    return e1000_send(f, frame_len);
}

static int send_ipv4(const uint8_t *dst_mac, const uint8_t *dst_ip,
                     uint8_t proto, const uint8_t *payload, uint16_t plen)
{
    return send_ipv4_from(our_ip, dst_mac, dst_ip, proto, payload, plen);
}

/* ---- ICMP ---- */
static void icmp_input(const uint8_t *f, uint16_t len, uint16_t ip_total)
{
    const uint8_t *ip = f + 14;
    uint32_t ihl = (uint32_t)(ip[0] & 0x0F) * 4;
    const uint8_t *icmp = ip + ihl;
    uint32_t icmp_len = (uint32_t)ip_total - ihl;
    if (len < 14 + ihl + 8 || icmp_len < 8)
        return;
    if (cksum(icmp, icmp_len) != 0) {   /* Phase 11: verify */
        stat_bad_cksum++;
        return;
    }

    if (icmp[0] == 0) {          /* echo reply: match the pending ping */
        if (ping_pending && be16(icmp + 4) == PING_ID
                          && be16(icmp + 6) == ping_seq) {
            ping_recv_tick = timer_ticks();
            ping_received = 1;
            ping_pending = 0;
        }
        return;
    }
    if (icmp[0] != 8)            /* echo request only */
        return;
    stat_icmp_rx++;

    static uint8_t seg[2048 - 14 - 20];
    if (icmp_len > sizeof(seg))
        return;
    kmemcpy(seg, icmp, icmp_len);
    seg[0] = 0;                  /* echo reply */
    seg[2] = 0; seg[3] = 0;
    put_be16(seg + 2, cksum(seg, icmp_len));
    if (send_ipv4(f + 6, ip + 12, 1, seg, (uint16_t)icmp_len) == 0) {
        stat_icmp_tx++;
        nputs("[net] icmp echo reply to ");
        nputip(ip + 12);
        nputs("\r\n");
    }
}

int net_ping_send(const uint8_t ip[4], const uint8_t mac[6], uint16_t seq)
{
    static const char payload[] = "myos-ping-payload";
    uint8_t seg[8 + sizeof(payload) - 1];
    seg[0] = 8;                  /* echo request */
    seg[1] = 0;
    seg[2] = 0; seg[3] = 0;
    put_be16(seg + 4, PING_ID);
    put_be16(seg + 6, seq);
    for (uint32_t i = 0; i < sizeof(payload) - 1; i++)
        seg[8 + i] = (uint8_t)payload[i];
    put_be16(seg + 2, cksum(seg, sizeof(seg)));
    ping_seq = seq;
    ping_received = 0;
    ping_pending = 1;
    ping_sent_tick = timer_ticks();
    if (send_ipv4(mac, ip, 1, seg, (uint16_t)sizeof(seg)) != 0) {
        ping_pending = 0;
        return -1;
    }
    stat_icmp_tx++;
    return 0;
}

int net_ping_result(uint32_t *rtt_ticks)
{
    if (ping_received) {
        *rtt_ticks = ping_recv_tick - ping_sent_tick;
        ping_received = 0;
        return 1;
    }
    if (ping_pending)
        return 0;
    return -1;
}


/* ---- DHCP client (Phase 8 inc.3) ----
 * Driven by SYS_DHCP: net_dhcp_start() broadcasts a DISCOVER (from
 * 0.0.0.0, broadcast-reply flag set so answers come to the broadcast
 * address our IPv4 input accepts before we have an address), the RX
 * task's dhcp_input() records the OFFER, net_dhcp_request() asks for
 * it, and the ACK commits our_ip/mask/gw/dns. */
static volatile int dhcp_state = 0;   /* 0 idle, 1 discover, 2 request, 3 bound, -1 nak */
static volatile int dhcp_have_offer = 0;
/* Unpredictable transaction IDs (Phase 19 inc.6):
 * net_random_id draws from SipHash-2-4 keyed by
 * the TSC-harvested boot secret (the Phase 13 ISN
 * machinery below), over a monotonic counter and
 * a per-protocol domain separator. Defined with
 * the ISN code; declared here for DHCP and DNS. */
#define NET_ID_DOMAIN_DNS  0x444E530000000000ull   /* "DNS" */
#define NET_ID_DOMAIN_DHCP 0x4448435000000000ull   /* "DHCP" */
static uint32_t net_random_id(uint64_t domain);

static uint32_t dhcp_xid = 0;
static uint8_t dhcp_offer_ip[4];
static uint8_t dhcp_server_ip[4];
static uint8_t dhcp_opt_mask[4];
static uint8_t dhcp_opt_gw[4];
static uint8_t dhcp_opt_dns[4];
static uint32_t dhcp_opt_lease = 0;    /* option 51 of the last message */
/* Lease bookkeeping (Phase 11 inc.3): renewal at T1 = lease/2,
 * rediscovery at T2 = 7/8 lease, driven by net_dhcp_tick(). */
static uint32_t dhcp_lease_secs = 0;   /* 0 = no lease known */
static uint32_t dhcp_bound_tick = 0;
static uint32_t dhcp_renewals = 0;

static void dhcp_send(uint8_t msg_type)
{
    static uint8_t bootp[300];
    for (int i = 0; i < 300; i++) bootp[i] = 0;
    bootp[0] = 1; bootp[1] = 1; bootp[2] = 6; bootp[3] = 0;
    put_be32(bootp + 4, dhcp_xid);
    put_be16(bootp + 10, 0x8000);          /* want broadcast replies */
    uint8_t mac[6];
    e1000_mac_addr(mac);
    mac_copy(bootp + 28, mac);
    bootp[236] = 0x63; bootp[237] = 0x82; bootp[238] = 0x53; bootp[239] = 0x63;
    uint8_t *o = bootp + 240;
    *o++ = 53; *o++ = 1; *o++ = msg_type;
    if (msg_type == 3) {                   /* REQUEST: what we want */
        *o++ = 50; *o++ = 4; ip_copy(o, dhcp_offer_ip); o += 4;
        *o++ = 54; *o++ = 4; ip_copy(o, dhcp_server_ip); o += 4;
    }
    *o++ = 55; *o++ = 3; *o++ = 1; *o++ = 3; *o++ = 6;
    *o++ = 255;
    uint16_t blen = (uint16_t)(o - bootp);
    static uint8_t udp[8 + 300];
    put_be16(udp + 0, 68);
    put_be16(udp + 2, 67);
    put_be16(udp + 4, (uint16_t)(8 + blen));
    udp[6] = 0; udp[7] = 0;
    for (uint16_t i = 0; i < blen; i++) udp[8 + i] = bootp[i];
    static const uint8_t zero_ip[4] = {0, 0, 0, 0};
    static const uint8_t bip[4] = {255, 255, 255, 255};
    static const uint8_t bmac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    send_ipv4_from(zero_ip, bmac, bip, 17, udp, (uint16_t)(8 + blen));
}

void net_dhcp_start(void)
{
    dhcp_xid = net_random_id(NET_ID_DOMAIN_DHCP);
    dhcp_have_offer = 0;
    dhcp_lease_secs = 0;
    dhcp_opt_lease = 0;
    dhcp_state = 1;
    dhcp_send(1);                          /* DISCOVER */
}

/* Periodic lease maintenance, called from the RX task loop. */
void net_dhcp_tick(void)
{
    if ((dhcp_state != 3 && dhcp_state != 4) || dhcp_lease_secs == 0)
        return;
    uint32_t lease_ticks = dhcp_lease_secs * 100;   /* PIT is 100 Hz */
    uint32_t elapsed = (uint32_t)timer_ticks() - dhcp_bound_tick;
    if (dhcp_state == 3 && elapsed >= lease_ticks / 2) {
        /* T1: ask the server to renew (broadcast REQUEST, as at
         * bind time; servers that ACK the bind ACK this too). */
        dhcp_xid = net_random_id(NET_ID_DOMAIN_DHCP);
        ip_copy(dhcp_offer_ip, our_ip);
        dhcp_state = 4;
        dhcp_send(3);
    } else if (dhcp_state == 4 && elapsed >= (lease_ticks * 7) / 8) {
        net_dhcp_start();   /* T2: renewal unanswered, rediscover */
    }
}

void net_dhcp_request(void)
{
    dhcp_state = 2;
    dhcp_send(3);                          /* REQUEST */
}

int net_dhcp_state(void) { return dhcp_state; }
int net_dhcp_have_offer(void) { return dhcp_have_offer; }

static void dhcp_input(const uint8_t *udp, uint32_t ulen)
{
    const uint8_t *p = udp + 8;
    uint32_t plen = ulen - 8;
    if (plen < 240 || p[0] != 2)
        return;
    if (be32(p + 4) != dhcp_xid)
        return;
    if (p[236] != 0x63 || p[237] != 0x82 || p[238] != 0x53 || p[239] != 0x63)
        return;
    uint8_t msg_type = 0;
    uint8_t server[4] = {0, 0, 0, 0};
    int have_server = 0;
    uint32_t o = 240;
    while (o + 1 < plen) {
        uint8_t code = p[o];
        if (code == 255)
            break;
        if (code == 0) { o++; continue; }
        uint8_t ln = p[o + 1];
        if (o + 2 + ln > plen)
            break;
        const uint8_t *v = p + o + 2;
        if (code == 53 && ln >= 1)
            msg_type = v[0];
        else if (code == 54 && ln >= 4) { ip_copy(server, v); have_server = 1; }
        else if (code == 1 && ln >= 4)
            ip_copy(dhcp_opt_mask, v);
        else if (code == 3 && ln >= 4)
            ip_copy(dhcp_opt_gw, v);
        else if (code == 6 && ln >= 4)
            ip_copy(dhcp_opt_dns, v);
        else if (code == 51 && ln >= 4)
            dhcp_opt_lease = be32(v);
        o += 2 + ln;
    }
    if (msg_type == 2 && dhcp_state == 1) {          /* OFFER */
        ip_copy(dhcp_offer_ip, p + 16);
        if (have_server)
            ip_copy(dhcp_server_ip, server);
        else
            ip_copy(dhcp_server_ip, p + 20);         /* siaddr */
        dhcp_have_offer = 1;
    } else if (msg_type == 5 && (dhcp_state == 2 || dhcp_state == 4)) {
        /* ACK: commit (initial bind or a Phase 11 renewal). */
        int renewing = (dhcp_state == 4);
        ip_copy(our_ip, p + 16);
        ip_copy(our_mask, dhcp_opt_mask);
        ip_copy(our_gw, dhcp_opt_gw);
        ip_copy(our_dns, dhcp_opt_dns);
        dhcp_lease_secs = dhcp_opt_lease;
        dhcp_bound_tick = (uint32_t)timer_ticks();
        dhcp_state = 3;
        if (renewing) {
            dhcp_renewals++;
            nputs("[net] dhcp renewed lease ");
            nputu(dhcp_lease_secs);
            nputs("s\r\n");
        } else {
            nputs("[net] dhcp bound ");
            nputip(our_ip);
            nputs(" gw ");
            nputip(our_gw);
            nputs("\r\n");
        }
    } else if (msg_type == 6) {                      /* NAK */
        if (dhcp_state == 4)
            net_dhcp_start();   /* renewal refused: rediscover */
        else
            dhcp_state = -1;
    }
}

void net_our_ip(uint8_t out[4]) { ip_copy(out, our_ip); }
void net_gateway(uint8_t out[4]) { ip_copy(out, our_gw); }

void net_dhcp_info(uint8_t ip[4], uint8_t gw[4], uint8_t mask[4],
                   uint8_t dns[4], uint32_t *lease_secs,
                   uint32_t *renewals)
{
    ip_copy(ip, our_ip);
    ip_copy(gw, our_gw);
    ip_copy(mask, our_mask);
    ip_copy(dns, our_dns);
    *lease_secs = dhcp_lease_secs;
    *renewals = dhcp_renewals;
}

/* Next hop for a destination: the gateway when off-link and one is
 * configured, else the destination itself. */
void net_route_ip(const uint8_t ip[4], uint8_t next_hop[4])
{
    int on_link = 1;
    for (int i = 0; i < 4; i++)
        if ((ip[i] & our_mask[i]) != (our_ip[i] & our_mask[i]))
            on_link = 0;
    static const uint8_t zero4[4] = {0, 0, 0, 0};
    if (!on_link && !ip_eq(our_gw, zero4))
        ip_copy(next_hop, our_gw);
    else
        ip_copy(next_hop, ip);
}


/* ---- DNS resolver (Phase 9 inc.1) ----
 * One outstanding A query. net_dns_query() sends it (the caller in
 * syscall.c resolves ARP first); the RX task's dns_input() matches
 * the response by id and walks the answers (names may be compressed)
 * to the first A record. */
#define DNS_CLIENT_PORT 53317
/* 0 idle, 1 waiting, 2 done; errors: -1 generic,
 * -4 NXDOMAIN, -5 no record at the end of the chain
 * (Phase 19 inc.4). */
static volatile int dns_state = 0;
static uint16_t dns_id = 0;
static uint8_t dns_result_ip[4];
static char dns_qname[128];   /* the ORIGINAL name (the cache key) */
static char dns_cur[128];     /* the name the in-flight query asks for */
static uint8_t dns_server_ip[4];
static uint8_t dns_server_mac[6];
static int dns_hops;          /* CNAME hops followed, this resolution */
/* String mode (Phase 19 inc.5): SYS_DNSQUERY asks
 * for TXT/MX/CNAME and receives the formatted
 * record as a string. String results are never
 * cached and never touch the A cache. */
static int dns_mode;          /* 0 = A, 1 = string */
static uint16_t dns_qtype;    /* requested type in string mode */
static uint16_t dns_wire_qtype = 1;  /* QTYPE of the in-flight query */
static char dns_str[2048];
static uint32_t dns_str_len;
static int dns_read_name(const uint8_t *p, uint32_t len, uint32_t off,
                         char *out, uint32_t outcap, uint32_t *next);
#define DNS_MAX_HOPS 8
static char dns_chain[DNS_MAX_HOPS + 1][128];  /* names visited */
static int dns_chain_n;

/* Answer cache (Phase 11 inc.3): 8 entries, TTL from the answer
 * (capped at 24 h), round-robin replacement. A hit completes the
 * query in net_dns_begin without sending a packet. */
#define DNS_CACHE_N 8
struct dns_ent { char name[128]; uint8_t ip[4]; uint32_t expiry; };
static struct dns_ent dns_cache[DNS_CACHE_N];
static int dns_cache_pos = 0;

static int dns_name_eq(const char *a, const char *b)
{
    for (int i = 0; i < 127; i++) {
        if (a[i] != b[i]) return 0;
        if (!a[i]) return 1;
    }
    return 1;
}

/* Build and send one A query for name to the stored
 * server (Phase 19 inc.4: factored out of
 * net_dns_begin so the CNAME follow can re-query). */
static int dns_send_query(const char *name)
{
    static uint8_t q[320];
    /* Fresh unpredictable ID per query (Phase 19
     * inc.6). The redraw loop guarantees it differs
     * from the previous query's ID, so a stale
     * response to that query can never be accepted
     * as this one's answer. */
    uint16_t id;
    do {
        id = (uint16_t)net_random_id(NET_ID_DOMAIN_DNS);
    } while (id == dns_id);
    q[0] = (uint8_t)(id >> 8); q[1] = (uint8_t)id;
    q[2] = 0x01; q[3] = 0x00;              /* RD set */
    q[4] = 0; q[5] = 1;                    /* QDCOUNT = 1 */
    q[6] = 0; q[7] = 0; q[8] = 0; q[9] = 0; q[10] = 0; q[11] = 0;
    uint32_t o = 12;
    const char *c = name;
    while (*c) {
        const char *dot = c;
        while (*dot && *dot != '.') dot++;
        uint32_t ln = (uint32_t)(dot - c);
        if (ln == 0 || ln > 63 || o + ln + 6 > sizeof(q))
            return -1;
        q[o++] = (uint8_t)ln;
        for (uint32_t i = 0; i < ln; i++) q[o++] = (uint8_t)c[i];
        c = (*dot == '.') ? dot + 1 : dot;
    }
    q[o++] = 0;
    q[o++] = (uint8_t)(dns_wire_qtype >> 8);
    q[o++] = (uint8_t)dns_wire_qtype;      /* QTYPE (Phase 19 inc.5) */
    q[o++] = 0; q[o++] = 1;                /* QCLASS IN */
    uint16_t qlen = (uint16_t)o;
    static uint8_t udp[8 + 320];
    put_be16(udp + 0, DNS_CLIENT_PORT);
    put_be16(udp + 2, 53);
    put_be16(udp + 4, (uint16_t)(8 + qlen));
    udp[6] = 0; udp[7] = 0;
    for (uint16_t i = 0; i < qlen; i++) udp[8 + i] = q[i];
    dns_id = id;
    dns_state = 1;
    return send_ipv4(dns_server_mac, dns_server_ip, 17,
                     udp, (uint16_t)(8 + qlen));
}

int net_dns_begin(const char *name, const uint8_t server_ip[4],
                  const uint8_t server_mac[6])
{
    int ni = 0;
    while (name[ni] && ni < 127) { dns_qname[ni] = name[ni]; ni++; }
    dns_qname[ni] = 0;
    int ci = 0;
    while (name[ci] && ci < 127) { dns_cur[ci] = name[ci]; ci++; }
    dns_cur[ci] = 0;
    int vi = 0;
    while (name[vi] && vi < 127) { dns_chain[0][vi] = name[vi]; vi++; }
    dns_chain[0][vi] = 0;
    dns_chain_n = 1;
    dns_hops = 0;
    dns_mode = 0;
    dns_wire_qtype = 1;
    ip_copy(dns_server_ip, server_ip);
    mac_copy(dns_server_mac, server_mac);
    uint32_t now = (uint32_t)timer_ticks();
    for (int i = 0; i < DNS_CACHE_N; i++) {
        if (dns_cache[i].name[0]
            && dns_name_eq(dns_cache[i].name, name)
            && (int32_t)(dns_cache[i].expiry - now) > 0) {
            ip_copy(dns_result_ip, dns_cache[i].ip);
            dns_state = 2;
            return 0;   /* cache hit: no packet sent */
        }
    }
    return dns_send_query(name);
}

/* 1 = done (out_ip filled), 0 = waiting, -4 NXDOMAIN,
 * -5 no record at the end of the chain, -1 other
 * error (Phase 19 inc.4). */
int net_dns_poll(uint8_t out_ip[4])
{
    if (dns_state == 2) {
        ip_copy(out_ip, dns_result_ip);
        return 1;
    }
    return dns_state < 0 ? dns_state : 0;
}

/* String-mode begin (Phase 19 inc.5): same chain
 * machinery as net_dns_begin, but the query
 * carries qtype and the A cache is neither read
 * nor written. */
int net_dns_str_begin(const char *name, const uint8_t server_ip[4],
                      const uint8_t server_mac[6], uint16_t qtype)
{
    int ni = 0;
    while (name[ni] && ni < 127) { dns_qname[ni] = name[ni]; ni++; }
    dns_qname[ni] = 0;
    int ci = 0;
    while (name[ci] && ci < 127) { dns_cur[ci] = name[ci]; ci++; }
    dns_cur[ci] = 0;
    int vi = 0;
    while (name[vi] && vi < 127) { dns_chain[0][vi] = name[vi]; vi++; }
    dns_chain[0][vi] = 0;
    dns_chain_n = 1;
    dns_hops = 0;
    dns_mode = 1;
    dns_qtype = qtype;
    dns_wire_qtype = qtype;
    dns_str_len = 0;
    ip_copy(dns_server_ip, server_ip);
    mac_copy(dns_server_mac, server_mac);
    return dns_send_query(name);
}

/* 1 = done (the formatted string, NUL-terminated,
 * is copied to out), 0 = waiting, -4/-5/-1 as
 * net_dns_poll. */
int net_dns_str_poll(char *out, uint32_t cap)
{
    if (dns_state == 2) {
        if (dns_str_len + 1 > cap) return -1;
        for (uint32_t i = 0; i < dns_str_len; i++) out[i] = dns_str[i];
        out[dns_str_len] = 0;
        return 1;
    }
    return dns_state < 0 ? dns_state : 0;
}

/* Format a TXT record's RDATA: the character-
 * strings concatenated in order, no separator.
 * Malformed RDATA or an over-long result is -1. */
static int dns_fmt_txt(const uint8_t *p, uint32_t rdata, uint16_t rdlen)
{
    uint32_t o = 0, w = 0;
    while (o < rdlen) {
        uint8_t sl = p[rdata + o];
        if (o + 1 + sl > rdlen) return -1;
        if (w + sl >= sizeof(dns_str)) return -1;
        for (uint8_t i = 0; i < sl; i++)
            dns_str[w++] = (char)p[rdata + o + 1 + i];
        o += 1 + sl;
    }
    dns_str[w] = 0;
    dns_str_len = w;
    return 0;
}

/* Format an MX record: "<pref decimal> <exchange>". */
static int dns_fmt_mx(const uint8_t *p, uint32_t len, uint32_t rdata,
                      uint16_t rdlen)
{
    if (rdlen < 3) return -1;
    unsigned pref = be16(p + rdata);
    char rev[8];
    int ri = 0;
    if (pref == 0) rev[ri++] = '0';
    while (pref) { rev[ri++] = (char)('0' + (pref % 10)); pref /= 10; }
    uint32_t w = 0;
    while (ri) dns_str[w++] = rev[--ri];
    dns_str[w++] = ' ';
    char nm[128];
    uint32_t dummy;
    if (dns_read_name(p, len, rdata + 2, nm, sizeof(nm), &dummy) < 0)
        return -1;
    for (int i = 0; nm[i]; i++) {
        if (w + 1 >= sizeof(dns_str)) return -1;
        dns_str[w++] = nm[i];
    }
    dns_str[w] = 0;
    dns_str_len = w;
    return 0;
}

/* Format a CNAME record: the expanded target name. */
static int dns_fmt_cname(const uint8_t *p, uint32_t len, uint32_t rdata)
{
    uint32_t dummy;
    if (dns_read_name(p, len, rdata, dns_str, sizeof(dns_str),
                      &dummy) < 0)
        return -1;
    uint32_t w = 0;
    while (dns_str[w]) w++;
    dns_str_len = w;
    return 0;
}

static int dns_name_ieq(const char *a, const char *b)
{
    for (int i = 0; i < 127; i++) {
        char ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + 32);
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + 32);
        if (ca != cb) return 0;
        if (!ca) return 1;
    }
    return 1;
}

/* Expand a possibly-compressed name at off into
 * dotted form in out (NUL-terminated). Bounded:
 * every read is range-checked, pointer jumps are
 * capped, and the output length is capped; any
 * malformation returns -1. *next receives the
 * offset just past the name at its original site
 * (past the pointer, when one was followed). */
static int dns_read_name(const uint8_t *p, uint32_t len, uint32_t off,
                         char *out, uint32_t outcap, uint32_t *next)
{
    uint32_t o = off, oi = 0, jumps = 0;
    int jumped = 0;
    for (;;) {
        if (o >= len) return -1;
        uint8_t c = p[o];
        if (c == 0) {
            if (!jumped) *next = o + 1;
            break;
        }
        if ((c & 0xC0) == 0xC0) {
            if (o + 1 >= len) return -1;
            if (!jumped) *next = o + 2;
            jumped = 1;
            o = ((uint32_t)(c & 0x3F) << 8) | p[o + 1];
            if (++jumps > 16) return -1;
            continue;
        }
        if (c & 0xC0) return -1;
        if (o + 1 + c > len) return -1;
        if (oi > 0) {
            if (oi + 1 >= outcap) return -1;
            out[oi++] = '.';
        }
        if (oi + c >= outcap) return -1;
        for (uint8_t i = 0; i < c; i++) out[oi++] = (char)p[o + 1 + i];
        o += 1 + c;
    }
    if (oi >= outcap) return -1;
    out[oi] = 0;
    return 0;
}

static int dns_skip_name(const uint8_t *p, uint32_t len, uint32_t off,
                         uint32_t *next)
{
    uint32_t i = off;
    for (;;) {
        if (i >= len) return -1;
        uint8_t c = p[i];
        if (c == 0) { *next = i + 1; return 0; }
        if ((c & 0xC0) == 0xC0) { *next = i + 2; return 0; }
        if (c & 0xC0) return -1;
        i += 1 + c;
    }
}

/* Process one response (Phase 19 inc.4). The A
 * record accepted must be OWNED by the name the
 * chain has reached — a decoy A for another name
 * is ignored. A CNAME for the current name is
 * followed: first by re-scanning THIS response for
 * the target, and when the target has no records
 * here, by re-querying the server for it. At most
 * DNS_MAX_HOPS follows per resolution; a repeated
 * name (loop) or the limit is a generic error.
 * Outcomes: state 2 with the A record (cached
 * under the ORIGINAL name with the A record's
 * TTL), -4 NXDOMAIN (any hop), -5 the chain ended
 * with no A record, -1 any other failure. Error
 * outcomes are never cached. */
static void dns_input(const uint8_t *udp, uint32_t ulen)
{
    if (dns_state != 1 || ulen < 8 + 12)
        return;
    const uint8_t *p = udp + 8;
    uint32_t len = ulen - 8;
    if (be16(p) != dns_id)
        return;
    uint8_t rcode = (uint8_t)(p[3] & 0x0F);
    if (rcode == 3) { dns_state = -4; return; }
    if (rcode != 0) { dns_state = -1; return; }
    uint16_t qd = be16(p + 4), an = be16(p + 6);
    uint32_t o = 12;
    for (uint16_t i = 0; i < qd; i++) {
        if (dns_skip_name(p, len, o, &o) < 0 || o + 4 > len) {
            dns_state = -1;
            return;
        }
        o += 4;
    }
    const uint32_t ans_off = o;
    char cur[128];
    int ci = 0;
    while (dns_cur[ci] && ci < 127) { cur[ci] = dns_cur[ci]; ci++; }
    cur[ci] = 0;
    int followed_here = 0;
    for (;;) {
        /* One scan of the answer section for cur. */
        uint32_t ao = ans_off;
        int have_match = 0;
        uint8_t a_ip[4];
        uint32_t a_ttl = 0;
        int have_cname = 0;
        char target[128];
        for (uint16_t i = 0; i < an; i++) {
            char owner[128];
            uint32_t noff;
            if (dns_read_name(p, len, ao, owner, sizeof(owner),
                              &noff) < 0 || noff + 10 > len) {
                dns_state = -1;
                return;
            }
            uint16_t type = be16(p + noff);
            uint32_t ttl = be32(p + noff + 4);
            uint16_t rdlen = be16(p + noff + 8);
            uint32_t rdata = noff + 10;
            if (rdata + rdlen > len) { dns_state = -1; return; }
            if (dns_name_ieq(owner, cur)) {
                if (dns_mode == 0 && type == 1 && rdlen == 4) {
                    ip_copy(a_ip, p + rdata);
                    a_ttl = ttl;
                    have_match = 1;
                    break;
                }
                if (dns_mode == 1 && type == dns_qtype) {
                    /* The requested string record, owned
                     * by the name the chain reached:
                     * format it (first match wins). */
                    int fr;
                    if (type == 16) fr = dns_fmt_txt(p, rdata, rdlen);
                    else if (type == 15) fr = dns_fmt_mx(p, len, rdata, rdlen);
                    else fr = dns_fmt_cname(p, len, rdata);
                    if (fr < 0) { dns_state = -1; return; }
                    have_match = 1;
                    break;
                }
                if (type == 5 && !have_cname) {
                    uint32_t dummy;
                    if (dns_read_name(p, len, rdata, target,
                                      sizeof(target), &dummy) < 0) {
                        dns_state = -1;
                        return;
                    }
                    have_cname = 1;
                }
            }
            ao = rdata + rdlen;
        }
        if (have_match) {
            if (dns_mode == 1) {
                dns_state = 2;   /* string result, never cached */
                return;
            }
            ip_copy(dns_result_ip, a_ip);
            dns_state = 2;
            if (a_ttl > 0) {   /* cache under the ORIGINAL name */
                uint32_t ttl = a_ttl;
                if (ttl > 86400) ttl = 86400;
                struct dns_ent *e = &dns_cache[dns_cache_pos];
                dns_cache_pos = (dns_cache_pos + 1) % DNS_CACHE_N;
                int ei = 0;
                while (dns_qname[ei] && ei < 127) { e->name[ei] = dns_qname[ei]; ei++; }
                e->name[ei] = 0;
                ip_copy(e->ip, a_ip);
                e->expiry = (uint32_t)timer_ticks() + ttl * 100;
            }
            return;
        }
        if (!have_cname) {
            if (followed_here) {
                /* The chain left this response: ask
                 * the server for the target. */
                int ti = 0;
                while (cur[ti] && ti < 127) { dns_cur[ti] = cur[ti]; ti++; }
                dns_cur[ti] = 0;
                if (dns_send_query(cur) != 0) dns_state = -1;
                return;   /* still waiting (or errored) */
            }
            dns_state = -5;   /* the chain ends with no A */
            return;
        }
        /* Follow the CNAME: hop budget + loop check. */
        if (dns_hops >= DNS_MAX_HOPS) { dns_state = -1; return; }
        for (int v = 0; v < dns_chain_n; v++)
            if (dns_name_ieq(target, dns_chain[v])) {
                dns_state = -1;   /* loop */
                return;
            }
        dns_hops++;
        int ti = 0;
        while (target[ti] && ti < 127) {
            dns_chain[dns_chain_n][ti] = target[ti];
            ti++;
        }
        dns_chain[dns_chain_n][ti] = 0;
        dns_chain_n++;
        int ki = 0;
        while (target[ki] && ki < 127) { cur[ki] = target[ki]; ki++; }
        cur[ki] = 0;
        followed_here = 1;
    }
}

void net_dns_server(uint8_t out[4]) { ip_copy(out, our_dns); }

/* ---- UDP: echo server on port 7 ---- */
/* ---- UDP datagrams for ring 3 (Phase 19 inc.3;
 * Phase 20 inc.7: per-socket queues) ----
 * Phase 19 gave ring 3 ONE claimed local port fed
 * by a 4-slot FIFO queue. Phase 20 inc.7 replaces
 * the single global claim with a table of UDP
 * sockets behind fd descriptions (FILE_SOCKET):
 * each socket has its own bound port and its own
 * 4-slot FIFO with the Phase 19 semantics carried
 * over unchanged — overflow drops the NEW
 * datagram and counts the drop; a queued datagram
 * larger than the receiver's cap is truncated at
 * dequeue (and one larger than the slot is
 * truncated at enqueue). The kernel-internal
 * consumers (DHCP 68, DNS 53317, echo 7) are
 * dispatched before the socket queues in
 * udp_input and their ports can neither be bound
 * nor used as a send source. */
#define UDPQ_N       4
#define UDPQ_PAYLOAD 1024
#define MAX_UDP_SOCKS 8
struct udp_sock {
    int      used;
    uint16_t port;          /* 0 = unbound */
    struct {
        uint8_t  data[UDPQ_PAYLOAD];
        uint16_t len;
        uint8_t  src_ip[4];
        uint16_t src_port;
    } q[UDPQ_N];
    int      head;          /* oldest slot */
    int      count;
    uint32_t drops;
};
static struct udp_sock udp_socks[MAX_UDP_SOCKS];
static uint16_t udp_next_eph = 49152;

static struct udp_sock *sock_get(int id)
{
    if (id < 0 || id >= MAX_UDP_SOCKS || !udp_socks[id].used)
        return 0;
    return &udp_socks[id];
}

static int sock_port_held(uint16_t port)
{
    for (int i = 0; i < MAX_UDP_SOCKS; i++)
        if (udp_socks[i].used && udp_socks[i].port == port)
            return 1;
    return 0;
}

int net_sock_alloc(void)
{
    for (int i = 0; i < MAX_UDP_SOCKS; i++) {
        if (!udp_socks[i].used) {
            udp_socks[i].used = 1;
            udp_socks[i].port = 0;
            udp_socks[i].head = 0;
            udp_socks[i].count = 0;
            udp_socks[i].drops = 0;
            return i;
        }
    }
    return -1;
}

int net_sock_bind(int id, uint16_t port)
{
    struct udp_sock *s = sock_get(id);
    if (!s) return -1;
    if (port == 0 || net_udp_port_reserved(port)) return -1;
    if (s->port != 0) return -1;          /* already bound */
    if (sock_port_held(port)) return -1; /* another live socket */
    s->port = port;
    s->head = 0;
    s->count = 0;
    return 0;
}

int net_sock_send(int id, const uint8_t dst_ip[4],
                  const uint8_t dst_mac[6], uint16_t dst_port,
                  const uint8_t *data, uint16_t len)
{
    struct udp_sock *s = sock_get(id);
    if (!s) return -1;
    uint16_t sport = s->port;
    if (sport == 0) {
        /* Implicit bind on first send (POSIX): the
         * first ephemeral port no live socket holds. */
        for (int tries = 0; tries < 61000 - 49152; tries++) {
            uint16_t cand = udp_next_eph;
            udp_next_eph++;
            if (udp_next_eph >= 61000) udp_next_eph = 49152;
            if (net_udp_port_reserved(cand) || sock_port_held(cand))
                continue;
            sport = cand;
            break;
        }
        if (sport == 0) return -1;
    }
    uint16_t sp = sport;
    if (net_udp_send(dst_ip, dst_mac, &sp, dst_port, data, len) != 0)
        return -1;
    s->port = sport;   /* record the (implicit) binding */
    return 0;
}

int net_sock_recv(int id, uint8_t *out, uint32_t cap,
                  uint8_t src_ip[4], uint16_t *src_port)
{
    struct udp_sock *s = sock_get(id);
    if (!s) return -1;
    if (s->count == 0) return 0;
    int slot = s->head;
    uint32_t n = s->q[slot].len;
    if (n > cap) n = cap;
    kmemcpy(out, s->q[slot].data, n);
    ip_copy(src_ip, s->q[slot].src_ip);
    *src_port = s->q[slot].src_port;
    s->head = (s->head + 1) % UDPQ_N;
    s->count--;
    return (int)n;
}

void net_sock_close(int id)
{
    struct udp_sock *s = sock_get(id);
    if (!s) return;
    s->used = 0;
    s->port = 0;
    s->head = 0;
    s->count = 0;
}

int net_udp_port_reserved(uint16_t port)
{
    return port == 7 || port == 68 || port == DNS_CLIENT_PORT;
}

int net_udp_send(const uint8_t dst_ip[4], const uint8_t dst_mac[6],
                 uint16_t *src_port_io, uint16_t dst_port,
                 const uint8_t *data, uint16_t len)
{
    if (len > UDPQ_PAYLOAD) return -1;
    uint16_t sport = *src_port_io;
    if (sport == 0) {
        sport = udp_next_eph;
        udp_next_eph++;
        if (udp_next_eph >= 61000) udp_next_eph = 49152;
    } else if (net_udp_port_reserved(sport)) {
        return -1;
    }
    static uint8_t udp[8 + UDPQ_PAYLOAD];
    put_be16(udp + 0, sport);
    put_be16(udp + 2, dst_port);
    put_be16(udp + 4, (uint16_t)(8 + len));
    udp[6] = 0; udp[7] = 0;      /* checksum 0, as DNS/DHCP */
    kmemcpy(udp + 8, data, len);
    if (send_ipv4(dst_mac, dst_ip, 17, udp, (uint16_t)(8 + len)) != 0)
        return -1;
    stat_udp_tx++;
    *src_port_io = sport;
    return 0;
}

static void udp_input(const uint8_t *f, uint16_t len, uint16_t ip_total)
{
    const uint8_t *ip = f + 14;
    uint32_t ihl = (uint32_t)(ip[0] & 0x0F) * 4;
    const uint8_t *udp = ip + ihl;
    uint32_t avail = (uint32_t)ip_total - ihl;
    if (len < 14 + ihl + 8 || avail < 8)
        return;
    uint16_t ulen = be16(udp + 4);
    if (ulen < 8 || ulen > avail)
        return;
    if (be16(udp + 6) != 0      /* 0 = no checksum, legal in IPv4 */
        && l4_cksum(ip + 12, ip + 16, 17, udp, ulen) != 0) {
        stat_bad_cksum++;       /* Phase 11: verify */
        return;
    }
    if (be16(udp + 2) == 68) {   /* DHCP client port */
        dhcp_input(udp, ulen);
        return;
    }
    if (be16(udp + 2) == DNS_CLIENT_PORT) {
        dns_input(udp, ulen);
        return;
    }
    if (be16(udp + 2) != 7) {
        /* Not a kernel consumer: the socket bound to
         * this port takes the datagram into its own
         * queue; anything else is dropped, as before. */
        for (int i = 0; i < MAX_UDP_SOCKS; i++) {
            struct udp_sock *sk = &udp_socks[i];
            if (!sk->used || sk->port != be16(udp + 2))
                continue;
            stat_udp_rx++;
            if (sk->count == UDPQ_N) {
                sk->drops++;   /* drop-newest */
                return;
            }
            int slot = (sk->head + sk->count) % UDPQ_N;
            uint32_t plen = (uint32_t)ulen - 8;
            if (plen > UDPQ_PAYLOAD) plen = UDPQ_PAYLOAD;
            kmemcpy(sk->q[slot].data, udp + 8, plen);
            sk->q[slot].len = (uint16_t)plen;
            ip_copy(sk->q[slot].src_ip, ip + 12);
            sk->q[slot].src_port = be16(udp + 0);
            sk->count++;
            return;
        }
        return;
    }
    stat_udp_rx++;

    static uint8_t seg[2048 - 14 - 20];
    if (ulen > sizeof(seg))
        return;
    kmemcpy(seg, udp, ulen);
    put_be16(seg + 0, be16(udp + 2));   /* src = the echo port */
    put_be16(seg + 2, be16(udp + 0));   /* dst = sender's port */
    seg[6] = 0; seg[7] = 0;             /* checksum 0 (legal in IPv4) */
    if (send_ipv4(f + 6, ip + 12, 17, seg, ulen) == 0) {
        stat_udp_tx++;
        nputs("[net] udp echo reply to ");
        nputip(ip + 12);
        nputs("\r\n");
    }
}

static void tcp_input(const uint8_t *f, uint16_t len, uint16_t ip_total);
static void ipv4_input(const uint8_t *f, uint16_t len)
{
    if (len < 14 + 20)
        return;
    const uint8_t *ip = f + 14;
    if ((ip[0] >> 4) != 4)
        return;
    uint16_t total = be16(ip + 2);
    if (total < 20 || 14 + total > len)
        return;
    uint32_t ihl = (uint32_t)(ip[0] & 0x0F) * 4;
    if (ihl < 20 || 14 + ihl > len)
        return;
    if (cksum(ip, ihl) != 0) {   /* Phase 11: verify header checksum */
        stat_bad_cksum++;
        return;
    }
    static const uint8_t bcast_ip[4] = {255, 255, 255, 255};
    if (!ip_eq(ip + 16, our_ip) && !ip_eq(ip + 16, bcast_ip))
        return;
    /* Phase 21 inc.4: fragmented datagrams are
     * refused by policy (no reassembly exists).
     * The check sits after the destination test
     * (fragments for other hosts are not ours to
     * count) and BEFORE arp_learn, so a refused
     * datagram has no side effects at all: it
     * neither dispatches nor teaches the cache. */
    uint16_t frag = be16(ip + 6);
    if ((frag & 0x2000) || (frag & 0x1FFF)) {   /* MF set or offset != 0 */
        stat_frag_drop++;
        return;
    }
    arp_learn(ip + 12, f + 6);
    if (ip[9] == 1)
        icmp_input(f, len, total);
    else if (ip[9] == 17)
        udp_input(f, len, total);
    else if (ip[9] == 6)
        tcp_input(f, len, total);
}

void net_input(const uint8_t *f, uint16_t len)
{
    if (len < 14)
        return;
    uint16_t type = be16(f + 12);
    if (type == 0x0806)
        arp_input(f, len);
    else if (type == 0x0800)
        ipv4_input(f, len);
    else
        log_frame(f, len);
}


/* ---- TCP (Phase 9 inc.2; connection table Phase 12 inc.1) ----
 * Per-connection state lives in a fixed table of TCP_MAX_CONN
 * slots; a client connection (Phase 20 inc.8: a socket fd's
 * connection) allocates one slot, as does the passive side.
 * Segment input demuxes by 4-tuple across
 * the table. In-order delivery only (out-of-order segments get a
 * duplicate ACK and are dropped), one unacked data segment with
 * timer-driven retransmit driven by the blocking syscall's wait
 * loop (net_tcp_retransmit). The RX task feeds tcp_input(). */
#define TCP_RX_CAP 2048
#define TCP_TX_CAP 1024
#define TCP_F_FIN 0x01
#define TCP_F_SYN 0x02
#define TCP_F_RST 0x04
#define TCP_F_PSH 0x08
#define TCP_F_ACK 0x10
enum { TCP_CLOSED = 0, TCP_SYN_SENT, TCP_ESTABLISHED, TCP_FIN_WAIT,
       TCP_CLOSE_WAIT, TCP_LAST_ACK, TCP_LISTEN, TCP_SYN_RCVD };
#define TCP_MAX_CONN 4
struct tcp_conn {
    int state;
    uint8_t peer_ip[4];
    uint8_t peer_mac[6];
    uint16_t peer_port, local_port;
    uint32_t snd_una, snd_nxt, rcv_nxt;
    uint8_t rx[TCP_RX_CAP];
    /* Head-indexed ring (opt-008, opt-001 finding 4):
     * the oldest unread byte is rx[rx_head], the
     * rx_len unread bytes run from there wrapping at
     * TCP_RX_CAP, and a read advances rx_head instead
     * of shifting the remainder. rx_head < TCP_RX_CAP
     * always; appends land at (rx_head + rx_len) %
     * TCP_RX_CAP. Occupancy is rx_len alone, exactly
     * as before the conversion. */
    uint32_t rx_head;
    uint32_t rx_len;
    /* Out-of-order reassembly (Phase 15 inc.3): ooo_buf[i]
     * holds the byte for sequence rcv_nxt + i when ooo_map[i]
     * is set. A pending FIN (arrived behind a gap) is recorded
     * as pfin/pfin_seq and consumed by the drain once rcv_nxt
     * reaches it; inserts and drains clamp at pfin_seq so data
     * can never jump past it. */
    uint8_t ooo_buf[TCP_RX_CAP];
    uint8_t ooo_map[TCP_RX_CAP];
    uint32_t pfin_seq;
    int pfin;
    uint8_t tx[TCP_TX_CAP];
    uint32_t tx_seq, tx_len;   /* unacked data: seq + length */
    uint32_t fin_seq;
    int fin_queued, peer_fin, error;
    int is_server;   /* slot belongs to the passive (listen) side */
    int fd_owned;    /* slot owned by a FILE_SOCKET description
                      * (Phase 20 inc.8): allocation (client connect
                      * and the passive-open claim) skips owned slots
                      * even when CLOSED, so a reset husk's error
                      * state stays readable by its fd until close;
                      * cleared only by the owner's close/abort */
    int listener;    /* server conns (Phase 20 inc.9): the
                      * tcp_conns[] index of the owning LISTEN
                      * slot, -1 for none; the listener owns the
                      * conn until accept claims it (fd_owned) */
    int backlog;     /* LISTEN slots: pending-queue bound */
    uint32_t queued_at; /* accept FIFO stamp, set when the
                      * handshake completes */
    /* Retransmission timing (Phase 15 inc.2): Jacobson/Karels
     * estimator in ticks (x1024 fixed point), the effective RTO
     * with backoff applied, and per-item send clocks. tx_time /
     * tx_rexmit track the SYN-or-data item (never simultaneously
     * outstanding); the FIN has its own clock (fin_time) and is
     * never sampled, so it needs no flag. Send clocks are set
     * ONLY when their item is (re)transmitted, never by ACK
     * sends. */
    int32_t srtt_fp, rttvar_fp;
    int have_rtt;
    uint32_t rto_base, rto;
    uint32_t tx_time;
    int tx_rexmit;
    int synack_retries;   /* tick SYN-ACK retransmits (inc.7) */
    uint32_t fin_time;
    /* Last receive window this connection advertised (Phase
     * 15 inc.4); the read path compares against it to decide
     * whether a window update is worth emitting. */
    uint32_t wnd_last;
    /* Phase 15 inc.5 (Reno) congestion state, all bytes.
     * cwnd/ssthresh evolve per the rules at tcp_cwnd_ack,
     * tcp_timeout_collapse and the fast-retransmit block in
     * tcp_input; in this one-segment-in-flight model they are
     * tracked state, never a send gate (queue_tx already
     * refuses while tx_len > 0, and cwnd never drops below one
     * segment). peer_wnd is the last window the peer advertised
     * (for the duplicate-ACK definition, not a send gate).
     * dup_count counts consecutive duplicate ACKs; in_recovery
     * suppresses a second fast retransmit for the same loss;
     * rto_episode makes ssthresh recomputed only on the first
     * timeout since snd_una last advanced. */
    uint32_t cwnd;
    uint32_t ssthresh;
    uint32_t peer_wnd;
    int dup_count;
    int in_recovery;
    int rto_episode;
};
static struct tcp_conn tcp_conns[TCP_MAX_CONN];
static uint32_t tcp_accept_seq;   /* FIFO stamps for accept */
/* The client connection in use by SYS_TCPECHO, or NULL. Slots in
 * state TCP_CLOSED are free. */

static void tcp_slot_free(struct tcp_conn *c);
static void tcp_re_clear(struct tcp_conn *c);
static int tcp_re_drain(struct tcp_conn *c);

/* One's-complement checksum over the pseudo-header + segment.
 * For sending, call with the segment's checksum field zeroed. For
 * receive verification, call over the segment as received (checksum
 * field included): a valid segment returns 0. */
static uint16_t l4_cksum(const uint8_t *src, const uint8_t *dst,
                         uint8_t proto, const uint8_t *seg, uint32_t len)
{
    uint32_t sum = 0;
    sum += (uint16_t)((src[0] << 8) | src[1]);
    sum += (uint16_t)((src[2] << 8) | src[3]);
    sum += (uint16_t)((dst[0] << 8) | dst[1]);
    sum += (uint16_t)((dst[2] << 8) | dst[3]);
    sum += proto;
    sum += len;
    uint32_t i = 0;
    for (; i + 1 < len; i += 2)
        sum += (uint16_t)((seg[i] << 8) | seg[i + 1]);
    if (i < len)
        sum += (uint16_t)(seg[i] << 8);
    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)~sum;
}

static uint16_t tcp_checksum(const uint8_t *src, const uint8_t *dst,
                             const uint8_t *seg, uint32_t len)
{
    return l4_cksum(src, dst, 6, seg, len);
}

static void tcp_send_raw(const uint8_t *dst_mac, const uint8_t *dst_ip,
                         uint16_t sport, uint16_t dport, uint32_t seq,
                         uint32_t ack, uint8_t flags, uint16_t window,
                         const uint8_t *data, uint32_t dlen)
{
    static uint8_t seg[20 + TCP_TX_CAP];
    put_be16(seg + 0, sport);
    put_be16(seg + 2, dport);
    put_be32(seg + 4, seq);
    put_be32(seg + 8, ack);
    seg[12] = 5 << 4;
    seg[13] = flags;
    put_be16(seg + 14, window);
    put_be16(seg + 16, 0);
    put_be16(seg + 18, 0);
    kmemcpy(seg + 20, data, dlen);
    put_be16(seg + 16, tcp_checksum(our_ip, dst_ip, seg, 20 + dlen));
    send_ipv4(dst_mac, dst_ip, 6, seg, (uint16_t)(20 + dlen));
}

/* The connection's free receive space (Phase 15 inc.4):
 * TCP_RX_CAP minus everything the receive side is holding —
 * delivered-but-unread bytes in rx (rx_len) plus buffered
 * out-of-order bytes (set bits in ooo_map). The two sets are
 * disjoint (rx bytes sit below rcv_nxt, map bytes at or above
 * it) and a drain moves bytes between them without changing
 * the total, so nothing double-counts; duplicates never set
 * new map bits (first write wins) and bytes below rcv_nxt are
 * head-trimmed at insert, so retransmissions cannot inflate
 * occupancy either. A peer that overfills anyway (inserts
 * ignore the advertised window) can push occupancy past
 * capacity; the result clamps at 0, never negative. This is
 * THE window every connection segment advertises. */
static uint32_t tcp_rcv_window(struct tcp_conn *c)
{
    uint32_t occ = c->rx_len;
    for (uint32_t i = 0; i < TCP_RX_CAP; i++)
        if (c->ooo_map[i])
            occ++;
    return occ >= TCP_RX_CAP ? 0 : TCP_RX_CAP - occ;
}

static void tcp_send_seg(struct tcp_conn *c, uint8_t flags,
                         const uint8_t *data, uint32_t dlen)
{
    uint32_t w = tcp_rcv_window(c);
    c->wnd_last = w;
    tcp_send_raw(c->peer_mac, c->peer_ip, c->local_port, c->peer_port,
                 c->snd_nxt, c->rcv_nxt, flags, (uint16_t)w, data, dlen);
}

/* ---- Retransmission timing (Phase 15 inc.2) ----
 * Jacobson/Karels RTO estimation replacing the fixed 100-tick
 * threshold. Bounds, in ticks (PIT is 100 Hz): the initial RTO
 * before any sample is 100 (1 s), so handshake behaviour is
 * unchanged until measured; RTO_MIN is 20 (200 ms — the
 * retransmit drivers run on 10-tick syscall wait slices, so a
 * floor of two slices keeps the first backoff doubling visible
 * on the wire; it is also Linux's RTO_MIN precedent, and a
 * deliberate deviation from RFC 6298's 1 s SHOULD, stated in
 * the inc.2 report); RTO_MAX is 6000 (60 s, the RFC 6298 cap
 * shape, beyond every syscall wait bound here). */
/* Receiver silly-window threshold (Phase 15 inc.4): a
 * window update from a nonzero base is emitted once the
 * window has grown by at least this much — a quarter of the
 * receive capacity. */
#define TCP_SWS_THRESH 512
/* Phase 15 inc.5 (Reno): the send side's segment unit. The tx
 * path caps one segment at TCP_TX_CAP, so one segment IS the
 * MSS-equivalent every congestion formula below uses. */
#define TCP_SEG         TCP_TX_CAP
#define TCP_CWND_MAX    65535u
#define TCP_SSTHRESH_INIT 65535u   /* slow start until the first loss */
/* Timer-driven SYN-ACK retransmits per half-open
 * slot before the server tick frees it (Phase 19
 * inc.7; the Linux tcp_synack_retries precedent).
 * With RTO_INIT 100 ticks doubling per retransmit
 * to the 6000 cap, the worst-case half-open
 * lifetime is 100+200+400+800+1600+3200 = 6300
 * ticks (~63 s) from the SYN. */
#define TCP_SYNACK_RETRIES 5
#define TCP_RTO_INIT 100
#define TCP_RTO_MIN 20
#define TCP_RTO_MAX 6000
#define RTT_SHIFT 10

static uint32_t tcp_rto(const struct tcp_conn *c)
{
    return c->rto;
}

static void tcp_rtt_init(struct tcp_conn *c)
{
    c->srtt_fp = 0;
    c->rttvar_fp = 0;
    c->have_rtt = 0;
    c->rto_base = TCP_RTO_INIT;
    c->rto = TCP_RTO_INIT;
    c->tx_rexmit = 0;
}

/* One Karn-valid RTT sample (the measured segment was sent
 * exactly once). Updates the estimator and collapses any
 * backoff: this is the ONLY place rto returns to rto_base
 * (RFC 6298 section 5 — resetting backoff on any ACK advance
 * would pin the RTO at a stale base whenever the true RTT
 * exceeds it, because every ACK would then cover a
 * retransmitted segment and no sample could ever land).
 * Fixed-point form reviewed with Claude: err computed once
 * from the old SRTT, R clamped before shifting, RTO rounded
 * up, granularity term max(1 tick, 4*RTTVAR). */
static void tcp_rtt_sample(struct tcp_conn *c, uint32_t r)
{
    if (r == 0)
        r = 1;   /* sub-tick RTT: the 10 ms clock cannot resolve it */
    if (r > TCP_RTO_MAX)
        r = TCP_RTO_MAX;
    int32_t r_fp = (int32_t)(r << RTT_SHIFT);
    if (!c->have_rtt) {
        c->srtt_fp = r_fp;
        c->rttvar_fp = r_fp / 2;
        c->have_rtt = 1;
    } else {
        int32_t err = r_fp - c->srtt_fp;
        int32_t aerr = err < 0 ? -err : err;
        c->rttvar_fp += (aerr - c->rttvar_fp) / 4;
        c->srtt_fp += err / 8;
    }
    int32_t var4 = 4 * c->rttvar_fp;
    if (var4 < (1 << RTT_SHIFT))
        var4 = 1 << RTT_SHIFT;
    uint32_t rto = (uint32_t)((c->srtt_fp + var4
                               + (1 << RTT_SHIFT) - 1) >> RTT_SHIFT);
    if (rto < TCP_RTO_MIN)
        rto = TCP_RTO_MIN;
    if (rto > TCP_RTO_MAX)
        rto = TCP_RTO_MAX;
    c->rto_base = rto;
    c->rto = rto;
}

/* Exponential backoff: a timer-driven retransmit doubles the
 * effective RTO (capped). The caller stamps the item's clock
 * and rexmit flag. */
static void tcp_backoff(struct tcp_conn *c)
{
    c->rto = c->rto * 2;
    if (c->rto > TCP_RTO_MAX)
        c->rto = TCP_RTO_MAX;
}

/* Phase 15 inc.5: slow-start / congestion-avoidance growth,
 * called once per ACK that advances snd_una over new sequence
 * space. Slow start adds one segment per ACK; congestion
 * avoidance adds SEG*SEG/cwnd, roughly one segment per RTT
 * (the integer increment is >= 16 at any cwnd up to the cap,
 * never a stalling zero). */
static void tcp_cwnd_ack(struct tcp_conn *c)
{
    if (c->cwnd < c->ssthresh)
        c->cwnd += TCP_SEG;
    else
        c->cwnd += (TCP_SEG * TCP_SEG) / c->cwnd;
    if (c->cwnd > TCP_CWND_MAX)
        c->cwnd = TCP_CWND_MAX;
}

/* Phase 15 inc.5: resend the unacked tail of the tx segment.
 * Shared by the timer path (tcp_conn_retransmit) and fast
 * retransmit; deliberately does NOT back the RTO off — the
 * timer path calls tcp_backoff itself, fast retransmit must
 * not. Restamps the item clock (the retransmit gets a full
 * RTO; RFC 6298 5.1's start-only-if-stopped is the one
 * deviation, noted in the inc.5 report) and sets tx_rexmit,
 * so no RTT sample is ever taken from this item (Karn). */
static void tcp_resend_tx(struct tcp_conn *c)
{
    uint32_t off = c->snd_una - c->tx_seq;
    uint32_t n = c->tx_len - off;
    uint32_t save = c->snd_nxt;
    c->snd_nxt = c->snd_una;
    tcp_send_seg(c, TCP_F_PSH | TCP_F_ACK, c->tx + off, n);
    c->snd_nxt = save;
    c->tx_time = (uint32_t)timer_ticks();
    c->tx_rexmit = 1;
}

/* Phase 15 inc.5: the timeout half of Reno, run alongside
 * tcp_backoff at a timer-driven data/FIN resend (never for
 * SYN/SYN-ACK resends: congestion state for a connection with
 * nothing in flight is meaningless, and touching ssthresh
 * there would silently end slow start). ssthresh is
 * recomputed only on the FIRST timeout of an episode
 * (rto_episode, cleared when snd_una advances) — RFC 5681
 * 3.1 holds it constant across repeated retransmissions of
 * the same segment. ssthresh = max(cwnd/2, 2*SEG): the cwnd
 * form is a deliberate deviation from RFC 5681 eq. 4
 * (FlightSize/2), because FlightSize <= SEG in this model
 * would pin every reduction to the 2*SEG floor. cwnd always
 * collapses to one segment. The serial line prints old->new
 * whenever either value changed, which is what makes the
 * evolution observable; the caller resends BEFORE this runs,
 * so the print never delays the retransmit. */
static void tcp_timeout_collapse(struct tcp_conn *c)
{
    uint32_t oc = c->cwnd, os = c->ssthresh;
    if (!c->rto_episode) {
        uint32_t ns = c->cwnd / 2;
        if (ns < 2 * TCP_SEG)
            ns = 2 * TCP_SEG;
        c->ssthresh = ns;
        c->rto_episode = 1;
    }
    c->cwnd = TCP_SEG;
    c->dup_count = 0;
    c->in_recovery = 0;
    if (c->cwnd != oc || c->ssthresh != os) {
        nputs("[tcp] timeout cwnd=");
        nputu(oc);
        nputs("->");
        nputu(c->cwnd);
        nputs(" ssthresh=");
        nputu(os);
        nputs("->");
        nputu(c->ssthresh);
        nputs("\r\n");
    }
}

/* Unpredictable ISNs (Phase 13 inc.4, review-009; RFC 6528
 * shape, design reviewed with Claude): ISN = clock + F(4-tuple,
 * secret), where the clock is the raw TSC and F is SipHash-2-4
 * keyed by a boot secret harvested from TSC/PIT tick-edge
 * jitter. A blind attacker who knows uptime and one connection's
 * ISN learns nothing about any other connection's. The previous
 * formula (a tick counter XOR a fixed constant) was computable
 * from uptime alone. Seeded lazily on first use (task context;
 * the PIT is long running by then). */
static uint64_t isn_k0, isn_k1;
static int isn_ready;

#define ROTL64(x, b) (uint64_t)(((x) << (b)) | ((x) >> (64 - (b))))
#define SIPROUND do { \
        v0 += v1; v1 = ROTL64(v1, 13); v1 ^= v0; v0 = ROTL64(v0, 32); \
        v2 += v3; v3 = ROTL64(v3, 16); v3 ^= v2; \
        v0 += v3; v3 = ROTL64(v3, 21); v3 ^= v0; \
        v2 += v1; v1 = ROTL64(v1, 17); v1 ^= v2; v2 = ROTL64(v2, 32); \
    } while (0)

/* SipHash-2-4 over two 64-bit words (fixed 16-byte input). */
static uint64_t siphash_2w(uint64_t m0, uint64_t m1)
{
    uint64_t v0 = isn_k0 ^ 0x736f6d6570736575ull;
    uint64_t v1 = isn_k1 ^ 0x646f72616e646f6dull;
    uint64_t v2 = isn_k0 ^ 0x6c7967656e657261ull;
    uint64_t v3 = isn_k1 ^ 0x7465646279746573ull;
    uint64_t b  = 16ull << 56;

    v3 ^= m0; SIPROUND; SIPROUND; v0 ^= m0;
    v3 ^= m1; SIPROUND; SIPROUND; v0 ^= m1;
    v3 ^= b;  SIPROUND; SIPROUND; v0 ^= b;
    v2 ^= 0xff; SIPROUND; SIPROUND; SIPROUND; SIPROUND;
    return v0 ^ v1 ^ v2 ^ v3;
}

static void tcp_isn_seed(void)
{
    uint64_t a = timer_tsc(), b = 0;
    for (int i = 0; i < 16; i++) {
        uint32_t t = timer_ticks();
        while (timer_ticks() == t)
            ;
        uint64_t s = timer_tsc();
        a = ROTL64(a, 7) ^ s;
        b = (b + s) * 0x9E3779B97F4A7C15ull;
    }
    isn_k0 = a; isn_k1 = b;
    isn_k0 = siphash_2w(a, b);           /* whiten the key */
    isn_k1 = siphash_2w(b, a);
    isn_ready = 1;
}

static uint64_t net_id_ctr;

static uint32_t net_random_id(uint64_t domain)
{
    if (!isn_ready) tcp_isn_seed();
    net_id_ctr++;
    return (uint32_t)siphash_2w(net_id_ctr, domain);
}

static uint32_t ip4_word(const uint8_t ip[4])
{
    return ((uint32_t)ip[0] << 24) | ((uint32_t)ip[1] << 16)
         | ((uint32_t)ip[2] << 8) | (uint32_t)ip[3];
}

static uint32_t tcp_isn(const uint8_t rip[4], uint16_t lport,
                        uint16_t rport)
{
    if (!isn_ready) tcp_isn_seed();
    uint64_t f = siphash_2w(
        ((uint64_t)ip4_word(our_ip) << 32) | ip4_word(rip),
        ((uint64_t)lport << 16) | rport);
    /* Clock term (~microsecond TSC steps) keeps ISNs for the
     * same 4-tuple increasing across incarnations. */
    return (uint32_t)(timer_tsc() >> 12) + (uint32_t)f;
}

/* TCP client connections for socket fds (Phase 20
 * inc.8): the bespoke path's single global tcp_cur
 * is gone. A client connection is an ordinary
 * tcp_conns[] slot owned by its FILE_SOCKET
 * description (fd_owned), allocated and freed
 * through the indexed surface below; tcp_input
 * already demuxed by 4-tuple across the whole
 * table, so no input change was needed. */
int net_tcp_connect_idx(const uint8_t ip[4], const uint8_t mac[6],
                        uint16_t port)
{
    struct tcp_conn *c = 0;
    int idx = -1;
    for (int i = 0; i < TCP_MAX_CONN; i++)
        if (tcp_conns[i].state == TCP_CLOSED && !tcp_conns[i].fd_owned) {
            c = &tcp_conns[i];
            idx = i;
            break;
        }
    if (!c)
        return -1;
    c->fd_owned = 1;
    ip_copy(c->peer_ip, ip);
    mac_copy(c->peer_mac, mac);
    c->peer_port = port;
    c->local_port = (uint16_t)(49152 + (timer_ticks() & 0x3FF));
    c->snd_una = c->snd_nxt = tcp_isn(c->peer_ip, c->local_port,
                                      c->peer_port);
    c->rcv_nxt = 0;
    c->rx_head = 0;
    c->rx_len = 0;
    c->tx_len = 0;
    c->fin_queued = 0;
    c->peer_fin = 0;
    c->error = 0;
    c->is_server = 0;
    tcp_re_clear(c);
    tcp_rtt_init(c);
    c->state = TCP_SYN_SENT;
    tcp_send_seg(c, TCP_F_SYN, 0, 0);
    c->tx_time = (uint32_t)timer_ticks();
    c->snd_nxt++;   /* SYN consumes a sequence number */
    return idx;
}

static struct tcp_conn *tcp_conn_idx(int idx)
{
    if (idx < 0 || idx >= TCP_MAX_CONN || !tcp_conns[idx].fd_owned)
        return 0;
    return &tcp_conns[idx];
}

int net_tcp_conn_state_idx(int idx)
{
    struct tcp_conn *c = tcp_conn_idx(idx);
    return c ? c->state : TCP_CLOSED;
}

int net_tcp_conn_error_idx(int idx)
{
    struct tcp_conn *c = tcp_conn_idx(idx);
    return c ? c->error : 1;
}

/* Per-connection data surface (Phase 12 inc.3, generalised from
 * the client-only versions; the factoring, the can_send gate and
 * the no-slot server semantics follow a design draft from Claude,
 * adapted to this file). Client wrappers below keep their exact
 * pre-inc.3 checks and NULL behaviour. */
static int tcp_conn_acked(const struct tcp_conn *c)
{
    return c->tx_len == 0 && !c->fin_queued;
}

static int tcp_conn_eof(const struct tcp_conn *c)
{
    return c->peer_fin && c->rx_len == 0;
}

int net_tcp_conn_acked_idx(int idx)
{
    struct tcp_conn *c = tcp_conn_idx(idx);
    return c ? tcp_conn_acked(c) : 1;
}

int net_tcp_conn_eof_idx(int idx)
{
    struct tcp_conn *c = tcp_conn_idx(idx);
    return c ? tcp_conn_eof(c) : 1;
}

/* Server-side send gate: ESTABLISHED, or CLOSE_WAIT (the peer's
 * FIN is in but our direction is still open, so data that arrived
 * with the FIN can still be answered). Never once our FIN is
 * queued: new data would sit at or after fin_seq. */
static int tcp_conn_can_send(const struct tcp_conn *c)
{
    if (c->fin_queued)
        return 0;
    return c->state == TCP_ESTABLISHED || c->state == TCP_CLOSE_WAIT;
}

/* Copy into the connection's single tx slot and transmit. The
 * caller has done all checks. */
static void tcp_conn_queue_tx(struct tcp_conn *c, const uint8_t *data,
                              uint32_t len)
{
    kmemcpy(c->tx, data, len);
    c->tx_seq = c->snd_nxt;
    c->tx_len = len;
    tcp_send_seg(c, TCP_F_PSH | TCP_F_ACK, data, len);
    c->tx_time = (uint32_t)timer_ticks();
    c->tx_rexmit = 0;
    c->snd_nxt += len;
}

/* ---- Out-of-order reassembly (Phase 15 inc.3) ----
 * Design reviewed with Claude. Every data segment in a
 * synchronised state is inserted into the byte map (head
 * trimmed with a signed comparison, tail trimmed at the
 * receive window and at any pending FIN, first write wins so
 * retransmitted bytes can never rewrite buffered ones), and
 * the drain moves the contiguous prefix into rx, advancing
 * rcv_nxt only by bytes actually delivered there — which is
 * what keeps tcp_conn_eof's condition (peer_fin && rx_len
 * == 0) sound: a FIN is consumed only once every byte before
 * it is in rx or already read. */

static void tcp_re_clear(struct tcp_conn *c)
{
    for (uint32_t i = 0; i < TCP_RX_CAP; i++)
        c->ooo_map[i] = 0;
    c->pfin = 0;
    c->pfin_seq = 0;
    c->wnd_last = TCP_RX_CAP;   /* nothing advertised yet */
    c->cwnd = TCP_SEG;
    c->ssthresh = TCP_SSTHRESH_INIT;
    c->peer_wnd = 65535u;
    c->dup_count = 0;
    c->in_recovery = 0;
    c->rto_episode = 0;
}

static void tcp_re_insert(struct tcp_conn *c, uint32_t seq,
                          const uint8_t *data, uint32_t dlen)
{
    if ((int32_t)(seq - c->rcv_nxt) < 0) {
        uint32_t cut = c->rcv_nxt - seq;
        if (cut >= dlen)
            return;   /* entirely already delivered */
        data += cut;
        dlen -= cut;
        seq = c->rcv_nxt;
    }
    uint32_t off = seq - c->rcv_nxt;
    uint32_t lim = TCP_RX_CAP;
    if (c->pfin) {
        uint32_t pl = c->pfin_seq - c->rcv_nxt;
        if (pl < lim)
            lim = pl;
    }
    if (off >= lim)
        return;
    if (dlen > lim - off)
        dlen = lim - off;
    for (uint32_t i = 0; i < dlen; i++) {
        if (!c->ooo_map[off + i]) {
            c->ooo_buf[off + i] = data[i];
            c->ooo_map[off + i] = 1;
        }
    }
}

#define RE_FIN_ACKED 1   /* drain consumed the FIN and ACKed it */
#define RE_FREED 2       /* ... and freed the slot (FIN_WAIT) */

/* Move the contiguous buffered prefix into rx; consume a
 * pending FIN the prefix completes. The FIN's ACK is sent
 * here, before any slot free, mirroring the old direct FIN
 * path's ordering; callers consult the returned mask so no
 * second ACK is emitted for the same event. */
static int tcp_re_drain(struct tcp_conn *c)
{
    int mask = 0;
    uint32_t lim = TCP_RX_CAP;
    if (c->pfin) {
        uint32_t pl = c->pfin_seq - c->rcv_nxt;
        if (pl < lim)
            lim = pl;
    }
    uint32_t k = 0;
    while (k < lim && c->ooo_map[k])
        k++;
    uint32_t room = TCP_RX_CAP - c->rx_len;
    uint32_t n = k < room ? k : room;
    if (n) {
        /* Ring append at (rx_head + rx_len), in up
         * to two spans when it wraps (opt-008). */
        uint32_t tail = c->rx_head + c->rx_len;
        if (tail >= TCP_RX_CAP)
            tail -= TCP_RX_CAP;
        uint32_t span = TCP_RX_CAP - tail;
        if (span > n)
            span = n;
        kmemcpy(c->rx + tail, c->ooo_buf, span);
        if (n > span)
            kmemcpy(c->rx, c->ooo_buf + span, n - span);
        c->rx_len += n;
        c->rcv_nxt += n;
        kmemmove(c->ooo_buf, c->ooo_buf + n, TCP_RX_CAP - n);
        kmemmove(c->ooo_map, c->ooo_map + n, TCP_RX_CAP - n);
        for (uint32_t i = TCP_RX_CAP - n; i < TCP_RX_CAP; i++)
            c->ooo_map[i] = 0;
    }
    if (c->pfin && c->rcv_nxt == c->pfin_seq) {
        c->pfin = 0;
        c->rcv_nxt++;
        c->peer_fin = 1;
        for (uint32_t i = 0; i < TCP_RX_CAP; i++)
            c->ooo_map[i] = 0;
        tcp_send_seg(c, TCP_F_ACK, 0, 0);
        mask |= RE_FIN_ACKED;
        if (c->state == TCP_ESTABLISHED)
            c->state = TCP_CLOSE_WAIT;
        else if (c->state == TCP_FIN_WAIT) {
            tcp_slot_free(c);
            mask |= RE_FREED;
        }
    }
    return mask;
}

static int tcp_conn_recv(struct tcp_conn *c, uint8_t *out, uint32_t cap)
{
    uint32_t rn0 = c->rcv_nxt;
    int m = tcp_re_drain(c);
    uint32_t n = c->rx_len < cap ? c->rx_len : cap;
    /* Copy out from rx_head, in up to two spans
     * when the unread run wraps, then advance the
     * head (opt-008: the per-read remainder shift
     * that used to sit here is gone; unread bytes
     * never move). */
    uint32_t span = TCP_RX_CAP - c->rx_head;
    if (span > n)
        span = n;
    kmemcpy(out, c->rx + c->rx_head, span);
    if (n > span)
        kmemcpy(out + span, c->rx, n - span);
    c->rx_head += n;
    if (c->rx_head >= TCP_RX_CAP)
        c->rx_head -= TCP_RX_CAP;
    c->rx_len -= n;
    m |= tcp_re_drain(c);
    /* Bytes the recv path itself drained were never ACKed by
     * tcp_input (they were stuck behind a full rx); ACK them
     * now, unless the drain already ACKed a consumed FIN or
     * freed the slot. */
    int acked = (m & (RE_FIN_ACKED | RE_FREED)) != 0;
    if (!acked && c->rcv_nxt != rn0) {
        tcp_send_seg(c, TCP_F_ACK, 0, 0);
        acked = 1;
    }
    /* Window update (Phase 15 inc.4): if this read freed
     * receive space the peer has not been told about, say so
     * now instead of waiting for inbound traffic. Reopening
     * from an advertised zero always emits (a compliant
     * sender is parked until it hears otherwise); growth
     * from a nonzero base emits once it reaches
     * TCP_SWS_THRESH, so small reads do not dribble the
     * window forward an ACK at a time. */
    if (!acked && !(m & RE_FREED)) {
        uint32_t w = tcp_rcv_window(c);
        if (w > c->wnd_last
            && (c->wnd_last == 0 || w - c->wnd_last >= TCP_SWS_THRESH))
            tcp_send_seg(c, TCP_F_ACK, 0, 0);
    }
    return (int)n;
}

/* Returns the bytes queued (at most one segment:
 * len is clamped to the tx slot capacity), -2 when
 * the tx slot is busy (would block), -1 on a hard
 * error (not established, or the error flag set). */
int net_tcp_conn_send_idx(int idx, const uint8_t *data, uint32_t len)
{
    struct tcp_conn *c = tcp_conn_idx(idx);
    if (!c || c->error)
        return -1;
    if (c->state != TCP_ESTABLISHED)
        return -1;
    if (c->tx_len > 0)
        return -2;
    if (len > TCP_TX_CAP)
        len = TCP_TX_CAP;
    tcp_conn_queue_tx(c, data, len);
    return (int)len;
}

int net_tcp_conn_recv_idx(int idx, uint8_t *out, uint32_t cap)
{
    struct tcp_conn *c = tcp_conn_idx(idx);
    if (!c)
        return 0;
    return tcp_conn_recv(c, out, cap);
}

static void tcp_close_conn(struct tcp_conn *c)
{
    if (c->state == TCP_ESTABLISHED || c->state == TCP_CLOSE_WAIT) {
        c->fin_seq = c->snd_nxt;
        c->fin_queued = 1;
        tcp_send_seg(c, TCP_F_FIN | TCP_F_ACK, 0, 0);
        c->fin_time = (uint32_t)timer_ticks();
        c->snd_nxt++;
        c->state = (c->state == TCP_CLOSE_WAIT) ? TCP_LAST_ACK : TCP_FIN_WAIT;
    }
}

/* Free a connection slot (Phase 12 inc.4, review-001): every
 * path that closes a slot goes through here so cleanup is not
 * path-dependent. Clears the server flag and the data state;
 * error is deliberately preserved (the client close paths read
 * it after an RST). */
static void tcp_slot_free(struct tcp_conn *c)
{
    c->state = TCP_CLOSED;
    c->is_server = 0;
    c->listener = -1;
    c->backlog = 0;
    c->queued_at = 0;
    c->synack_retries = 0;
    c->rx_head = 0;
    c->rx_len = 0;
    c->tx_len = 0;
    c->fin_queued = 0;
    c->peer_fin = 0;
    tcp_re_clear(c);
}

/* Send a RST for a live connection and free its slot. */
static void tcp_conn_reset(struct tcp_conn *c)
{
    tcp_send_seg(c, TCP_F_RST | TCP_F_ACK, 0, 0);
    tcp_slot_free(c);
}

/* Received data the owner never read: contiguous bytes,
 * a pending out-of-order FIN, or any reassembly byte. */
static int tcp_conn_has_unread(struct tcp_conn *c)
{
    if (c->rx_len > 0 || c->pfin)
        return 1;
    for (uint32_t i = 0; i < TCP_RX_CAP; i++)
        if (c->ooo_map[i])
            return 1;
    return 0;
}

/* Description close (Phase 20 inc.8): FIN on last
 * close for a live connection (tcp_close_conn),
 * immediate free for a husk or an aborted
 * handshake; ownership always ends here. A slot
 * left in FIN_WAIT is governed by its state
 * machine from here on: allocation only takes
 * CLOSED slots, and tcp_input frees it when the
 * FIN exchange completes. */
void net_tcp_conn_close_idx(int idx)
{
    struct tcp_conn *c = tcp_conn_idx(idx);
    if (!c)
        return;
    /* Close with unread received data (Phase 20 inc.9):
     * RST instead of FIN, and the slot frees at once. */
    if ((c->state == TCP_ESTABLISHED || c->state == TCP_CLOSE_WAIT)
        && tcp_conn_has_unread(c)) {
        tcp_conn_reset(c);
        c->fd_owned = 0;
        return;
    }
    if (c->state == TCP_ESTABLISHED || c->state == TCP_CLOSE_WAIT)
        tcp_close_conn(c);
    else if (c->state != TCP_FIN_WAIT && c->state != TCP_LAST_ACK)
        tcp_slot_free(c);
    c->fd_owned = 0;
}

/* A failed connect: free the slot outright and
 * end ownership; the description stays open and
 * unconnected, so a later connect can retry. */
void net_tcp_conn_abort_idx(int idx)
{
    struct tcp_conn *c = tcp_conn_idx(idx);
    if (!c)
        return;
    if (c->state != TCP_FIN_WAIT && c->state != TCP_LAST_ACK)
        tcp_slot_free(c);
    c->fd_owned = 0;
}

/* Retransmit whatever is unacked once its item clock reaches
 * the connection's computed RTO (Phase 15 inc.2). Called from
 * the blocking syscall's wait loop. Each resend restamps the
 * item's clock, marks it retransmitted (Karn: its ACK can no
 * longer be sampled) and doubles the effective RTO. */
static void tcp_conn_retransmit(struct tcp_conn *c)
{
    if (!c)
        return;
    uint32_t now = (uint32_t)timer_ticks();
    if (c->state == TCP_SYN_SENT) {
        if (now - c->tx_time < tcp_rto(c))
            return;
        c->snd_nxt--;
        tcp_send_seg(c, TCP_F_SYN, 0, 0);
        c->snd_nxt++;
        c->tx_time = now;
        c->tx_rexmit = 1;
        tcp_backoff(c);
    } else if (c->tx_len > 0 && c->snd_una < c->tx_seq + c->tx_len) {
        if (now - c->tx_time < tcp_rto(c))
            return;
        tcp_resend_tx(c);
        tcp_timeout_collapse(c);
        tcp_backoff(c);
    } else if (c->fin_queued && c->snd_una <= c->fin_seq) {
        if (now - c->fin_time < tcp_rto(c))
            return;
        uint32_t save = c->snd_nxt;
        c->snd_nxt = c->fin_seq;
        tcp_send_seg(c, TCP_F_FIN | TCP_F_ACK, 0, 0);
        c->snd_nxt = save;
        c->fin_time = now;
        tcp_timeout_collapse(c);
        tcp_backoff(c);
    }
}

void net_tcp_retransmit(void)
{
    /* Phase 20 inc.8: every client slot (server
     * connections keep their driver in
     * net_tcp_server_tick). */
    for (int i = 0; i < TCP_MAX_CONN; i++) {
        struct tcp_conn *c = &tcp_conns[i];
        if (!c->is_server && c->state != TCP_CLOSED)
            tcp_conn_retransmit(c);
    }
}

/* ---- TCP listeners (Phase 20 inc.9): the fd-shaped server ----
 * A LISTEN slot is owned by the listener's FILE_SOCKET
 * description (fd_owned). A bare SYN to the listening port
 * claims a free slot in tcp_input (subject to the backlog)
 * and completes the handshake there; the queued connection
 * carries the listener's index until accept claims it. */
int net_tcp_listen_idx(uint16_t port, int backlog)
{
    if (backlog < 1)
        backlog = 1;
    if (backlog > TCP_MAX_CONN)
        backlog = TCP_MAX_CONN;
    for (int i = 0; i < TCP_MAX_CONN; i++) {
        struct tcp_conn *c = &tcp_conns[i];
        if (c->state == TCP_CLOSED && !c->fd_owned) {
            c->state = TCP_LISTEN;
            c->local_port = port;
            c->is_server = 1;
            c->fd_owned = 1;
            c->backlog = backlog;
            c->listener = -1;
            c->error = 0;
            return i;
        }
    }
    return -1;
}

int net_tcp_port_listened(uint16_t port)
{
    for (int i = 0; i < TCP_MAX_CONN; i++)
        if (tcp_conns[i].state == TCP_LISTEN
            && tcp_conns[i].local_port == port)
            return 1;
    return 0;
}

/* Claim the oldest handshake-completed queued connection
 * of listener lidx for the accepting description. */
int net_tcp_accept_idx(int lidx)
{
    if (lidx < 0 || lidx >= TCP_MAX_CONN
        || tcp_conns[lidx].state != TCP_LISTEN)
        return -1;
    struct tcp_conn *best = 0;
    int best_idx = -1;
    for (int i = 0; i < TCP_MAX_CONN; i++) {
        struct tcp_conn *c = &tcp_conns[i];
        if (c->listener == lidx && !c->fd_owned
            && (c->state == TCP_ESTABLISHED
                || c->state == TCP_CLOSE_WAIT)
            && (!best || c->queued_at < best->queued_at)) {
            best = c;
            best_idx = i;
        }
    }
    if (!best)
        return -1;
    best->fd_owned = 1;
    best->listener = -1;   /* ownership moves to the
                            * accepting description; the
                            * listener no longer scans it
                            * (a FIN_WAIT accepted conn must
                            * not be mistaken for queued) */
    return best_idx;
}

/* Listener close (Phase 20 inc.9): every queued-but-
 * unaccepted connection is reset (RST) and freed;
 * already-accepted connections belong to their own
 * descriptions and are unaffected. The listener slot
 * itself frees and ownership ends. */
void net_tcp_listener_close_idx(int lidx)
{
    if (lidx < 0 || lidx >= TCP_MAX_CONN)
        return;
    struct tcp_conn *lst = &tcp_conns[lidx];
    if (lst->state != TCP_LISTEN)
        return;
    for (int i = 0; i < TCP_MAX_CONN; i++) {
        struct tcp_conn *c = &tcp_conns[i];
        if (i != lidx && c->listener == lidx
            && c->state != TCP_CLOSED)
            tcp_conn_reset(c);
    }
    tcp_slot_free(lst);
    lst->fd_owned = 0;
}

/* Hand a claimed connection back to its listener's
 * queue (accept could not install an fd for it). */
void net_tcp_conn_unown_idx(int idx)
{
    struct tcp_conn *c = tcp_conn_idx(idx);
    if (c)
        c->fd_owned = 0;
}

/* Listener teardown on owner DEATH (Phase 20 inc.9):
 * the listener slot frees, but queued connections are
 * DETACHED (listener = -1), not reset - the inc.6
 * orphan semantics: a half-open slot keeps
 * retransmitting its SYN-ACKs from the RX task and is
 * cleaned up by SYN_RCVD expiry. An explicit close
 * (net_tcp_listener_close_idx) resets them instead. */
void net_tcp_listener_detach_idx(int lidx)
{
    if (lidx < 0 || lidx >= TCP_MAX_CONN)
        return;
    struct tcp_conn *lst = &tcp_conns[lidx];
    if (lst->state != TCP_LISTEN)
        return;
    for (int i = 0; i < TCP_MAX_CONN; i++) {
        struct tcp_conn *c = &tcp_conns[i];
        if (i != lidx && c->listener == lidx
            && c->state != TCP_CLOSED)
            c->listener = -1;
    }
    tcp_slot_free(lst);
    lst->fd_owned = 0;
}

int net_tcp_conn_peer_idx(int idx, uint8_t ip[4], uint16_t *port)
{
    struct tcp_conn *c = tcp_conn_idx(idx);
    if (!c)
        return -1;
    ip_copy(ip, c->peer_ip);
    *port = c->peer_port;
    return 0;
}

/* Retransmit drivers for server slots (SYN-ACK and FIN), called
 * from the blocking accept/close syscalls like the client's are
 * from SYS_TCPECHO's wait loops. */
void net_tcp_server_tick(void)
{
    uint32_t now = (uint32_t)timer_ticks();
    for (int i = 0; i < TCP_MAX_CONN; i++) {
        struct tcp_conn *c = &tcp_conns[i];
        if (!c->is_server)
            continue;
        if (c->state == TCP_SYN_RCVD) {
            if (now - c->tx_time < tcp_rto(c))
                continue;
            if (c->synack_retries >= TCP_SYNACK_RETRIES) {
                /* Half-open expiry (Phase 19 inc.7):
                 * the retransmit budget is spent, so
                 * the slot frees itself. Silent: no
                 * segment is sent. */
                tcp_slot_free(c);
                continue;
            }
            uint32_t save = c->snd_nxt;
            c->snd_nxt = c->snd_una;
            tcp_send_seg(c, TCP_F_SYN | TCP_F_ACK, 0, 0);
            c->snd_nxt = save;
            c->tx_time = now;
            c->tx_rexmit = 1;
            c->synack_retries++;
            tcp_backoff(c);
        } else {
            /* Full data-then-FIN retransmit for the accepted
             * connection (Phase 12 inc.3); a no-op for LISTEN
             * and CLOSED slots. */
            tcp_conn_retransmit(c);
        }
    }
}

static void tcp_input(const uint8_t *f, uint16_t len, uint16_t ip_total)
{
    (void)len;   /* frame length; the IP total length is authoritative */
    const uint8_t *ip = f + 14;
    uint16_t ihl = (uint16_t)((ip[0] & 0x0F) * 4);
    if (ip_total < (uint16_t)(ihl + 20))
        return;
    const uint8_t *t = ip + ihl;
    uint16_t seg_len = (uint16_t)(ip_total - ihl);
    uint16_t doff = (uint16_t)((t[12] >> 4) * 4);
    if (doff < 20 || seg_len < doff)
        return;
    const uint8_t *data = t + doff;
    uint32_t dlen = seg_len - doff;
    uint16_t sport = be16(t), dport = be16(t + 2);
    uint32_t seq = be32(t + 4), ack = be32(t + 8);
    uint8_t flags = t[13];
    uint16_t seg_win = be16(t + 14);
    const uint8_t *src_ip = ip + 12;

    if (l4_cksum(src_ip, ip + 16, 6, t, seg_len) != 0) {
        stat_bad_cksum++;   /* Phase 11: drop silently, not even an RST */
        return;
    }
    /* Demux by 4-tuple across the connection table. */
    struct tcp_conn *c = 0;
    int any_open = 0;
    for (int i = 0; i < TCP_MAX_CONN; i++) {
        struct tcp_conn *sl = &tcp_conns[i];
        if (sl->state == TCP_CLOSED || sl->state == TCP_LISTEN)
            continue;
        any_open = 1;
        if (ip_eq(src_ip, sl->peer_ip) && sport == sl->peer_port
            && dport == sl->local_port)
            c = sl;
    }
    if (!c) {
        /* Passive open (Phase 12 inc.2): a bare SYN to the listening
         * port claims a free slot and is answered with a SYN-ACK.
         * Table full: drop the SYN; the peer may retry. */
        if ((flags & TCP_F_SYN) && !(flags & TCP_F_ACK)) {
            struct tcp_conn *lst = 0, *ns = 0;
            for (int i = 0; i < TCP_MAX_CONN; i++) {
                if (tcp_conns[i].state == TCP_LISTEN
                    && tcp_conns[i].local_port == dport)
                    lst = &tcp_conns[i];
                if (!ns && tcp_conns[i].state == TCP_CLOSED
                    && !tcp_conns[i].fd_owned)
                    ns = &tcp_conns[i];
            }
            if (lst) {
                int lidx = (int)(lst - tcp_conns);
                int queued = 0;
                for (int i = 0; i < TCP_MAX_CONN; i++) {
                    struct tcp_conn *q = &tcp_conns[i];
                    if (q->listener == lidx && !q->fd_owned
                        && (q->state == TCP_SYN_RCVD
                            || q->state == TCP_ESTABLISHED
                            || q->state == TCP_CLOSE_WAIT))
                        queued++;
                }
                /* Backlog full (Phase 20 inc.9): the SYN is
                 * dropped silently - no RST, no slot consumed;
                 * the peer's retransmit can succeed once a
                 * queue slot frees. Table full (ns == 0) drops
                 * the same way. */
                if (ns && queued < lst->backlog) {
                    ip_copy(ns->peer_ip, src_ip);
                    mac_copy(ns->peer_mac, f + 6);
                    ns->peer_port = sport;
                    ns->local_port = dport;
                    ns->snd_una = ns->snd_nxt =
                        tcp_isn(ns->peer_ip, ns->local_port,
                                ns->peer_port);
                    ns->rcv_nxt = seq + 1;
                    ns->rx_head = 0;
                    ns->rx_len = 0;
                    ns->tx_len = 0;
                    ns->fin_queued = 0;
                    ns->peer_fin = 0;
                    ns->error = 0;
                    ns->synack_retries = 0;
                    ns->is_server = 1;
                    ns->listener = lidx;
                    tcp_re_clear(ns);
                    tcp_rtt_init(ns);
                    ns->state = TCP_SYN_RCVD;
                    tcp_send_seg(ns, TCP_F_SYN | TCP_F_ACK, 0, 0);
                    ns->tx_time = (uint32_t)timer_ticks();
                    ns->snd_nxt++;   /* SYN consumes a sequence number */
                }
                return;
            }
        }
        if (any_open)
            return;   /* open table, wrong tuple: drop (pre-table behaviour) */
        if (flags & TCP_F_RST)
            return;
        /* RFC 793 reset for a segment with no connection. */
        if (flags & TCP_F_ACK)
            tcp_send_raw(f + 6, src_ip, dport, sport, ack, 0, TCP_F_RST, 0, 0, 0);
        else
            tcp_send_raw(f + 6, src_ip, dport, sport, 0,
                         seq + dlen + ((flags & TCP_F_SYN) ? 1 : 0)
                             + ((flags & TCP_F_FIN) ? 1 : 0),
                         TCP_F_RST | TCP_F_ACK, 0, 0, 0);
        return;
    }
    if (flags & TCP_F_RST) {
        /* Phase 13 inc.4 (review-009): a reset must prove it
         * belongs to this connection before it may free the
         * slot; anything else is dropped silently (no free, no
         * error, no reply). Demux above never returns a LISTEN
         * or CLOSED slot, so c is always a live connection. */
        if (c->state == TCP_SYN_RCVD) {
            /* Acceptable only as the answer to our SYN-ACK:
             * seq must be the next byte expected from the peer. */
            if (seq != c->rcv_nxt)
                return;
            tcp_slot_free(c);   /* half-open refused: free the slot */
            return;
        }
        if (c->state == TCP_SYN_SENT) {
            /* rcv_nxt is not yet meaningful; per RFC 9293 the
             * reset counts only if it acknowledges our SYN. */
            if (!(flags & TCP_F_ACK) || ack != c->snd_nxt)
                return;
            c->error = 1;
            tcp_slot_free(c);
            return;
        }
        /* Synchronised states: seq must lie in the receive
         * window [rcv_nxt, rcv_nxt + TCP_RX_CAP) — the window
         * every segment advertises. The modular subtraction
         * handles sequence wraparound. */
        if ((uint32_t)(seq - c->rcv_nxt) >= TCP_RX_CAP)
            return;
        c->error = 1;
        tcp_slot_free(c);
        return;
    }
    if (c->state == TCP_SYN_RCVD) {
        if ((flags & TCP_F_SYN) && seq == c->rcv_nxt - 1) {
            /* Retransmitted SYN: resend the SYN-ACK. The
             * SYN-ACK has now been sent twice, so its ACK can
             * never be sampled (Karn); restamp its clock so
             * the server tick does not fire a second resend
             * on top of this one. The RTO itself is untouched
             * (this resend is peer-driven, not timer-driven). */
            uint32_t save = c->snd_nxt;
            c->snd_nxt = c->snd_una;
            tcp_send_seg(c, TCP_F_SYN | TCP_F_ACK, 0, 0);
            c->snd_nxt = save;
            c->tx_time = (uint32_t)timer_ticks();
            c->tx_rexmit = 1;
        } else if ((flags & TCP_F_ACK) && ack == c->snd_nxt) {
            c->snd_una = ack;
            c->state = TCP_ESTABLISHED;
            c->queued_at = ++tcp_accept_seq;
            if (!c->tx_rexmit) {
                tcp_rtt_sample(c, (uint32_t)timer_ticks() - c->tx_time);
                /* The handshake ACK covers new sequence space
                 * (the SYN) and grows cwnd like any other —
                 * unless the SYN-ACK had to be retransmitted,
                 * when RFC 5681 keeps the window at one
                 * segment after a handshake loss. */
                tcp_cwnd_ack(c);
            }
        }
        return;
    }
    if (c->state == TCP_SYN_SENT) {
        if ((flags & (TCP_F_SYN | TCP_F_ACK)) == (TCP_F_SYN | TCP_F_ACK)
            && ack == c->snd_nxt) {
            c->snd_una = ack;
            c->rcv_nxt = seq + 1;
            c->state = TCP_ESTABLISHED;
            if (!c->tx_rexmit) {
                tcp_rtt_sample(c, (uint32_t)timer_ticks() - c->tx_time);
                /* Same handshake growth rule as the passive
                 * side: skipped if our SYN was retransmitted. */
                tcp_cwnd_ack(c);
            }
            tcp_send_seg(c, TCP_F_ACK, 0, 0);
        }
        return;
    }
    /* The peer's advertised window is tracked from every
     * segment that reaches the synchronised-state handling
     * (i.e. every acceptable segment); the duplicate-ACK
     * evaluation below compares against the PREVIOUS value. */
    uint32_t prev_wnd = c->peer_wnd;
    c->peer_wnd = seg_win;
    /* ACK processing: advance snd_una over data and FIN. */
    int ack_advanced = 0;
    if ((flags & TCP_F_ACK) && ack > c->snd_una && ack <= c->snd_nxt) {
        ack_advanced = 1;
        c->snd_una = ack;
        /* Any advance ends the duplicate run and the timeout
         * episode. Leaving fast recovery (RFC 5681 step 6):
         * cwnd deflates to ssthresh and this ACK does not also
         * grow it; otherwise the ACK grows cwnd per
         * tcp_cwnd_ack. */
        c->dup_count = 0;
        c->rto_episode = 0;
        if (c->in_recovery) {
            c->in_recovery = 0;
            c->cwnd = c->ssthresh;
        } else {
            tcp_cwnd_ack(c);
        }
        int data_done = 0;
        if (c->tx_len > 0 && ack >= c->tx_seq + c->tx_len) {
            c->tx_len = 0;
            data_done = 1;
        }
        if (data_done) {
            if (!c->tx_rexmit)
                tcp_rtt_sample(c, (uint32_t)timer_ticks() - c->tx_time);
            if (c->fin_queued)
                /* The FIN's clock restarts from the ACK of
                 * the data ahead of it (RFC 6298 5.3 shape),
                 * so a FIN sent behind unacked data is not
                 * resent spuriously between split ACKs. */
                c->fin_time = (uint32_t)timer_ticks();
        } else if (c->tx_len > 0 && c->tx_rexmit) {
            /* Partial advance over a retransmitted segment:
             * no sample can ever be taken from it, so simply
             * restart its retransmit clock. */
            c->tx_time = (uint32_t)timer_ticks();
        }
        if (c->fin_queued && ack > c->fin_seq) {
            c->fin_queued = 0;
            if (c->state == TCP_LAST_ACK)
                tcp_slot_free(c);
        }
    }
    /* Duplicate ACKs and fast retransmit (Phase 15 inc.5).
     * A segment counts as a duplicate ACK under RFC 5681's
     * definition: ACK flag set, it acknowledges nothing new
     * (ack == snd_una and the advance block above did not
     * fire), data is outstanding, it carries no data and no
     * SYN/FIN, and its advertised window is UNCHANGED from
     * the previous segment's — a window-changing ACK is a
     * window update, not a duplicate, and (like any other
     * non-duplicate ACK) resets the count rather than merely
     * not incrementing it. Duplicates are not counted while
     * in fast recovery (a second halving for the same loss
     * would be wrong; Reno inflates instead, which has no
     * meaning for one segment in flight) or while the peer's
     * window is zero (its ACKs are flow-control probes, not
     * loss signals). On the third: resend immediately — the
     * raw resend, NO RTO backoff — then set ssthresh =
     * max(cwnd/2, 2*SEG) (cwnd form: see tcp_timeout_collapse)
     * and cwnd = ssthresh, the simple fast-recovery form;
     * full Reno inflation exists to clock new data out during
     * recovery and there is no pipeline here to clock. The
     * resend goes out before the serial print. Nothing here
     * returns: the segment still flows into the data/FIN
     * handling below. */
    if ((flags & TCP_F_ACK) && !ack_advanced) {
        int is_dup = ack == c->snd_una && c->tx_len > 0 && dlen == 0
            && !(flags & (TCP_F_SYN | TCP_F_FIN))
            && seg_win == prev_wnd && prev_wnd != 0
            && !c->in_recovery;
        if (is_dup) {
            c->dup_count++;
            if (c->dup_count >= 3) {
                uint32_t oc = c->cwnd, os = c->ssthresh;
                uint32_t ns = c->cwnd / 2;
                if (ns < 2 * TCP_SEG)
                    ns = 2 * TCP_SEG;
                c->ssthresh = ns;
                c->cwnd = ns;
                c->in_recovery = 1;
                c->dup_count = 0;
                tcp_resend_tx(c);
                nputs("[tcp] fast-retransmit cwnd=");
                nputu(oc);
                nputs("->");
                nputu(c->cwnd);
                nputs(" ssthresh=");
                nputu(os);
                nputs("->");
                nputu(c->ssthresh);
                nputs("\r\n");
            }
        } else {
            c->dup_count = 0;
        }
    }
    /* Data and FIN (Phase 15 inc.3: reassembly). The FIN is
     * recorded BEFORE the segment's data is inserted, and the
     * insert and drain both clamp at its sequence, so data
     * can never jump past a pending FIN and strand it. The
     * drain consumes the FIN once the gap before it fills.
     * Exactly one ACK is emitted per segment: by the drain
     * when it consumes the FIN, otherwise here (which also
     * covers retransmitted FINs whose sequence has already
     * passed — the old code ACKed those never). Nothing is
     * inserted once the peer's FIN has been consumed. */
    int fin = (flags & TCP_F_FIN) != 0;
    if (fin && !c->peer_fin && !c->pfin) {
        uint32_t fend = seq + dlen;
        if ((int32_t)(fend - c->rcv_nxt) >= 0
            && fend - c->rcv_nxt <= TCP_RX_CAP) {
            c->pfin = 1;
            c->pfin_seq = fend;
        }
    }
    if (dlen > 0 && !c->peer_fin)
        tcp_re_insert(c, seq, data, dlen);
    int rm = tcp_re_drain(c);
    if ((dlen > 0 || fin || seq != c->rcv_nxt)
        && !(rm & (RE_FIN_ACKED | RE_FREED)))
        tcp_send_seg(c, TCP_F_ACK, 0, 0);   /* ack (or dup-ack) */
}

/* Phase 20 inc.6: does any connection have timer
 * work a retransmit driver could act on? Client
 * and server connections are all ordinary table
 * slots, so one scan covers both. LISTEN has no
 * timer work (its SYN_RCVD children are separate
 * slots). */
static int tcp_any_active(void)
{
    for (int i = 0; i < TCP_MAX_CONN; i++)
        if (tcp_conns[i].state != TCP_CLOSED &&
            tcp_conns[i].state != TCP_LISTEN)
            return 1;
    return 0;
}

void net_rx_task(void)
{
    uint8_t frame[2048];
    uint16_t len;
    e1000_set_rx_task(sched_current_task());
    for (;;) {
        net_dhcp_tick();
        /* Phase 20 inc.6: the TCP retransmit drivers
         * (client retransmit + server tick: SYN_RCVD
         * retransmit/expiry and accepted-connection
         * retransmit) are driven from THIS loop, not
         * from the bespoke syscalls' wait loops as
         * before. Retransmission therefore keeps
         * firing while no network syscall is in
         * flight — the precondition for blocking
         * socket fds, whose owner cannot drive
         * timers from a blocked read. The cadence
         * cannot delay a due retransmit beyond the
         * old syscall loops' granularity: while any
         * connection is active the fallback block
         * below is 10 ticks, exactly the old wait
         * slices (and frame arrivals iterate the
         * loop sooner); the 50-tick fallback remains
         * only for the no-connection case, where
         * the drivers are no-ops. A connection
         * created while this task sits in the
         * 50-tick block is still covered: its first
         * RTO is RTO_INIT (100 ticks), past the
         * wake, after which the 10-tick cadence
         * applies. No RTO/backoff/expiry constant
         * or semantics changed — only the driver
         * location and the block length choice. */
        net_tcp_retransmit();
        net_tcp_server_tick();
        int got = 0;
        while (e1000_recv(frame, &len)) {
            got = 1;
            net_input(frame, len);
        }
        if (!got)
            /* IRQ wakes us on arrival; the deadline is a
             * fallback poll in case an interrupt is ever
             * lost: 10 ticks while a connection is
             * active (inc.6), 50 when idle as before. */
            sched_block_current_io((uint64_t)timer_ticks() +
                                   (tcp_any_active() ? 10 : 50));
    }
}

void net_stack_stats(uint32_t *arp_rx, uint32_t *arp_tx,
                     uint32_t *icmp_rx, uint32_t *icmp_tx,
                     uint32_t *udp_rx, uint32_t *udp_tx,
                     uint32_t *bad_cksum, uint32_t *frag_drop)
{
    *arp_rx = stat_arp_rx;
    *arp_tx = stat_arp_tx;
    *icmp_rx = stat_icmp_rx;
    *icmp_tx = stat_icmp_tx;
    *udp_rx = stat_udp_rx;
    *udp_tx = stat_udp_tx;
    *bad_cksum = stat_bad_cksum;
    *frag_drop = stat_frag_drop;
}
