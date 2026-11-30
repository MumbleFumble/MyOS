/* socktest - UDP socket fd probe (Phase 20 inc.7).
 * Uses ONLY the socket syscalls (socket / bind /
 * sendto / recvfrom / close) against
 * scripts/udp_sock_peer.py at 192.168.77.1:9999:
 *  - two sockets bound to different ports each
 *    receive only their own datagrams (per-socket
 *    queues, no cross-talk), with the source
 *    ip/port reported;
 *  - a NONBLOCK socket's recvfrom on an empty
 *    queue returns -2 (E_WOULDBLOCK) at once;
 *  - a blocking recvfrom waits for a datagram
 *    the peer sends 2 s late.
 * Prints one "socktest: ok <name>" line per
 * check and "socktest: done" at the end. */
#include "../src/lib/syscall.h"

static long slen(const char *s) { long n = 0; while (s[n]) n++; return n; }
static void puts_u(const char *s) { sys_write(1, s, slen(s)); }

static int fails;
static void expect(const char *name, int ok)
{
    if (ok) { puts_u("socktest: ok "); puts_u(name); puts_u("\r\n"); }
    else { puts_u("socktest: FAIL "); puts_u(name); puts_u("\r\n"); fails++; }
}

static const unsigned char PEER[4] = {192, 168, 77, 1};
#define PEER_PORT 9999
#define PORT_A 41001
#define PORT_B 41002
#define PORT_C 41003

static char rxbuf[1025];
static struct recvfrom_args ra;

static long send_str(long fd, const char *s)
{
    struct sendto_args sa;
    sa.dst_port = PEER_PORT;
    sa.data = s;
    sa.len = (unsigned int)slen(s);
    return sys_sendto(fd, PEER, &sa);
}

static long recv_one(long fd, unsigned int cap)
{
    ra.buf = rxbuf;
    ra.cap = cap;
    ra.src_ip[0] = ra.src_ip[1] = ra.src_ip[2] = ra.src_ip[3] = 0;
    ra.src_port = 0;
    long n = sys_recvfrom(fd, &ra);
    if (n >= 0) rxbuf[n] = 0;
    return n;
}

static int rx_is(const char *s, long n)
{
    if (n != slen(s)) return 0;
    for (long i = 0; i < n; i++) if (rxbuf[i] != s[i]) return 0;
    return 1;
}

static int src_is_peer(void)
{
    return ra.src_ip[0] == 192 && ra.src_ip[1] == 168
        && ra.src_ip[2] == 77 && ra.src_ip[3] == 1
        && ra.src_port == PEER_PORT;
}

void _start(long argc, char **argv)
{
    (void)argc; (void)argv;

    long a = sys_socket(AF_INET, SOCK_DGRAM, 0);
    long b = sys_socket(AF_INET, SOCK_DGRAM, 0);
    expect("bind-a", a >= 3 && sys_bind(a, PORT_A) == 0);
    expect("bind-b", b >= 3 && sys_bind(b, PORT_B) == 0);

    /* Round trips: the peer answers hello-a with
     * reply-a to A plus only-b to B, and hello-b
     * with reply-b to B. */
    expect("send-a", send_str(a, "hello-a") == 7);
    send_str(b, "hello-b");
    long n = recv_one(a, 1024);
    expect("roundtrip-a", rx_is("reply-a", n) && src_is_peer());
    n = recv_one(b, 1024);
    expect("crosstalk-b", rx_is("only-b", n) && src_is_peer());
    n = recv_one(b, 1024);
    expect("roundtrip-b", rx_is("reply-b", n) && src_is_peer());

    /* NONBLOCK recvfrom on an empty queue: -2. */
    long c = sys_socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    int nb = (c >= 3 && sys_bind(c, PORT_C) == 0
              && recv_one(c, 1024) == -2);
    expect("nonblock-empty", nb);
    sys_close(c);

    /* Blocking recvfrom waits for the late reply. */
    send_str(a, "late");
    n = recv_one(a, 1024);
    expect("blocking-late", rx_is("late-reply", n) && src_is_peer());

    sys_close(a);
    sys_close(b);
    puts_u("socktest: done\r\n");
    sys_exit(fails ? 1 : 0);
}
