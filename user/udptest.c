/* udptest — ring-3 UDP service probe (Phase 19
 * inc.3). Talks to scripts/udp_ring3_peer.py at
 * 192.168.77.1:9999 and checks, in order:
 *  - claims on the kernel-reserved ports (0, 7
 *    echo, 68 DHCP, 53317 DNS) are refused with -1;
 *  - a send/recv round trip is byte-exact and the
 *    reply's source ip/port are reported;
 *  - the 4-slot receive queue drops the NEWEST
 *    datagrams on overflow: after a flood of 8,
 *    the first four are received in order;
 *  - the queue still works after the overflow;
 *  - a datagram larger than the receive cap is
 *    truncated to the cap, byte-exact.
 * Prints one "udptest: ok <name>" line per check. */
#include "../src/lib/syscall.h"

static long slen(const char *s) { long n = 0; while (s[n]) n++; return n; }
static void puts_u(const char *s) { sys_write(1, s, slen(s)); }
static void putnum(long v)
{
    char tmp[24], out[24];
    int i = 0, j = 0;
    if (v == 0) { puts_u("0"); return; }
    if (v < 0) { puts_u("-"); v = -v; }
    while (v) { tmp[i++] = (char)('0' + (v % 10)); v /= 10; }
    while (i) out[j++] = tmp[--i];
    out[j] = 0;
    puts_u(out);
}

static int fails;
static void expect(const char *name, int ok)
{
    if (ok) { puts_u("udptest: ok "); puts_u(name); puts_u("\r\n"); }
    else { puts_u("udptest: FAIL "); puts_u(name); puts_u("\r\n"); fails++; }
}

static const unsigned char PEER[4] = {192, 168, 77, 1};
#define PEER_PORT 9999

static char rxbuf[1025];
static struct udprecv_args ra;

static long send_str(unsigned short sport, const char *s)
{
    struct udpsend_args sa;
    sa.dst_port = PEER_PORT;
    sa.src_port = sport;
    sa.data = s;
    sa.len = (unsigned int)slen(s);
    return sys_udpsend(PEER, &sa);
}

static long recv_one(unsigned short port, unsigned int cap)
{
    ra.buf = rxbuf;
    ra.cap = cap;
    ra.src_ip[0] = ra.src_ip[1] = ra.src_ip[2] = ra.src_ip[3] = 0;
    ra.src_port = 0;
    long n = sys_udprecv(port, &ra);
    if (n >= 0) rxbuf[n] = 0;
    return n;
}

static int rx_is(const char *s, long n)
{
    if (n != slen(s)) return 0;
    for (long i = 0; i < n; i++) if (rxbuf[i] != s[i]) return 0;
    return 1;
}

void _start(long argc, char **argv)
{
    (void)argc; (void)argv;

    /* Reserved claims refused (each returns at
     * once; a successful claim would block). */
    expect("claim-port0", recv_one(0, 16) == -1);
    expect("claim-echo7", recv_one(7, 16) == -1);
    expect("claim-dhcp68", recv_one(68, 16) == -1);
    expect("claim-dns53317", recv_one(53317, 16) == -1);

    /* Round trip: ephemeral source, byte-exact
     * reply, source reported. */
    long sport = send_str(0, "udp-hello-19");
    expect("send-ephemeral", sport >= 49152 && sport < 61000);
    long n = recv_one((unsigned short)sport, 1024);
    expect("roundtrip-bytes", rx_is("udp-reply-19", n));
    expect("roundtrip-src",
           ra.src_ip[0] == 192 && ra.src_ip[1] == 168
           && ra.src_ip[2] == 77 && ra.src_ip[3] == 1
           && ra.src_port == PEER_PORT);

    /* Overflow: the peer floods f0..f7; the guest
     * waits before receiving, so the 4-slot queue
     * fills with f0..f3 and f4..f7 are dropped
     * (drop-newest). */
    expect("flood-send", send_str((unsigned short)sport, "flood") == sport);
    for (volatile unsigned long i = 0; i < 60000000UL; i++) { }
    const char *want[4] = { "f0", "f1", "f2", "f3" };
    int order_ok = 1;
    for (int k = 0; k < 4; k++) {
        n = recv_one((unsigned short)sport, 1024);
        if (!rx_is(want[k], n)) order_ok = 0;
    }
    expect("overflow-drop-newest", order_ok);

    /* The queue still works after the overflow. */
    expect("next-send", send_str((unsigned short)sport, "next") == sport);
    n = recv_one((unsigned short)sport, 1024);
    expect("after-overflow", rx_is("after", n));

    /* Truncation: a 200-byte datagram received
     * with cap 64 returns the first 64 bytes. */
    expect("big-send", send_str((unsigned short)sport, "big") == sport);
    n = recv_one((unsigned short)sport, 64);
    int trunc_ok = (n == 64);
    for (long i = 0; trunc_ok && i < 64; i++)
        if (rxbuf[i] != (char)('A' + (i % 26))) trunc_ok = 0;
    expect("truncate-at-cap", trunc_ok);

    puts_u("udptest: sport ");
    putnum(sport);
    puts_u("\r\n");
    puts_u("udptest: done\r\n");
    sys_exit(fails ? 1 : 0);
}
