/* udptest — ring-3 UDP service probe (Phase 19
 * inc.3; Phase 20 inc.7: ported to socket fds —
 * SYS_UDPSEND/SYS_UDPRECV are retired). Talks to
 * scripts/udp_ring3_peer.py at 192.168.77.1:9999
 * and checks, in order:
 *  - binds on the kernel-reserved ports (0, 7
 *    echo, 68 DHCP, 53317 DNS) are refused with -1;
 *  - a send/recv round trip on one socket fd is
 *    byte-exact and the reply's source ip/port are
 *    reported (the send implicitly binds an
 *    ephemeral port; the reply arriving on the
 *    same socket is the evidence);
 *  - the per-socket 4-slot receive queue drops
 *    the NEWEST datagrams on overflow: after a
 *    flood of 8, the first four are received in
 *    order;
 *  - the queue still works after the overflow;
 *  - a datagram larger than the receive cap is
 *    truncated to the cap, byte-exact.
 * Prints one "udptest: ok <name>" line per check. */
#include "../src/lib/syscall.h"

static long slen(const char *s) { long n = 0; while (s[n]) n++; return n; }
static void puts_u(const char *s) { sys_write(1, s, slen(s)); }
static int fails;
static void expect(const char *name, int ok)
{
    if (ok) { puts_u("udptest: ok "); puts_u(name); puts_u("\r\n"); }
    else { puts_u("udptest: FAIL "); puts_u(name); puts_u("\r\n"); fails++; }
}

static const unsigned char PEER[4] = {192, 168, 77, 1};
#define PEER_PORT 9999

static char rxbuf[1025];
static struct recvfrom_args ra;
static long sock_fd = -1;

static long send_str(const char *s)
{
    struct sendto_args sa;
    sa.dst_port = PEER_PORT;
    sa.data = s;
    sa.len = (unsigned int)slen(s);
    return sys_sendto(sock_fd, PEER, &sa);
}

static long recv_one(unsigned int cap)
{
    ra.buf = rxbuf;
    ra.cap = cap;
    ra.src_ip[0] = ra.src_ip[1] = ra.src_ip[2] = ra.src_ip[3] = 0;
    ra.src_port = 0;
    long n = sys_recvfrom(sock_fd, &ra);
    if (n >= 0) rxbuf[n] = 0;
    return n;
}

static int bind_refused(unsigned short port)
{
    long fd = sys_socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 0;
    long r = sys_bind(fd, port);
    sys_close(fd);
    return r == -1;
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

    /* Reserved binds refused. */
    expect("claim-port0", bind_refused(0));
    expect("claim-echo7", bind_refused(7));
    expect("claim-dhcp68", bind_refused(68));
    expect("claim-dns53317", bind_refused(53317));

    /* Round trip: the send implicitly binds an
     * ephemeral port; byte-exact reply on the same
     * socket, source reported. */
    sock_fd = sys_socket(AF_INET, SOCK_DGRAM, 0);
    expect("send-ephemeral", sock_fd >= 0
           && send_str("udp-hello-19") == 12);
    long n = recv_one(1024);
    expect("roundtrip-bytes", rx_is("udp-reply-19", n));
    expect("roundtrip-src",
           ra.src_ip[0] == 192 && ra.src_ip[1] == 168
           && ra.src_ip[2] == 77 && ra.src_ip[3] == 1
           && ra.src_port == PEER_PORT);

    /* Overflow: the peer floods f0..f7; the guest
     * waits before receiving, so the 4-slot queue
     * fills with f0..f3 and f4..f7 are dropped
     * (drop-newest). */
    expect("flood-send", send_str("flood") == 5);
    for (volatile unsigned long i = 0; i < 60000000UL; i++) { }
    const char *want[4] = { "f0", "f1", "f2", "f3" };
    int order_ok = 1;
    for (int k = 0; k < 4; k++) {
        n = recv_one(1024);
        if (!rx_is(want[k], n)) order_ok = 0;
    }
    expect("overflow-drop-newest", order_ok);

    /* The queue still works after the overflow. */
    expect("next-send", send_str("next") == 4);
    n = recv_one(1024);
    expect("after-overflow", rx_is("after", n));

    /* Truncation: a 200-byte datagram received
     * with cap 64 returns the first 64 bytes. */
    expect("big-send", send_str("big") == 3);
    n = recv_one(64);
    int trunc_ok = (n == 64);
    for (long i = 0; trunc_ok && i < 64; i++)
        if (rxbuf[i] != (char)('A' + (i % 26))) trunc_ok = 0;
    expect("truncate-at-cap", trunc_ok);

    sys_close(sock_fd);
    puts_u("udptest: done\r\n");
    sys_exit(fails ? 1 : 0);
}
