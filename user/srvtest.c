/* srvtest (Phase 20 inc.9): a TCP server built ONLY
 * from generic fd calls (socket/bind/listen/accept/
 * read/write/close). Modes:
 *   echo <port>    two sequential echo connections
 *                  (the peer reuses its source port
 *                  for the second: no TIME_WAIT), then
 *                  a third whose write after the
 *                  peer's RST must return -1 with no
 *                  SIGPIPE (the pinned mechanics)
 *   backlog <port> listen(1): accept A, then accept
 *                  B whose SYNs were dropped while A
 *                  filled the backlog
 *   rstq <port>    listen, let a connection queue,
 *                  close the listener: the peer must
 *                  see a RST for the queued connection
 *   unread <port>  accept, never read, close: the
 *                  peer must see RST, not FIN
 */
#include "../src/lib/syscall.h"

static void puts_u(const char *s)
{
    long n = 0;
    while (s[n]) n++;
    sys_write(1, s, n);
}

static int atoi_u(const char *s)
{
    int v = 0;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; }
    return v;
}

static void ok(const char *name)
{
    puts_u("srvtest: ok ");
    puts_u(name);
    puts_u("\r\n");
}

static void fail(const char *name)
{
    puts_u("srvtest: FAIL ");
    puts_u(name);
    puts_u("\r\n");
}

/* Wall-clock sleep via SYS_TIME (seconds resolution). */
static long now_s(void)
{
    sys_time_t t;
    sys_time(&t);
    return (long)t.hours * 3600 + (long)t.minutes * 60 + t.seconds;
}

static void sleep_s(long n)
{
    long t0 = now_s();
    while (now_s() - t0 < n)
        ;
}

static long listen_on(int port, long backlog)
{
    long lfd = sys_socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 3) return -1;
    if (sys_bind(lfd, port) != 0) { sys_close(lfd); return -1; }
    if (sys_listen(lfd, backlog) != 0) { sys_close(lfd); return -1; }
    return lfd;
}

static void write_all(long fd, const unsigned char *p, long n)
{
    long off = 0;
    while (off < n) {
        long w = sys_write(fd, p + off, n - off);
        if (w < 0) break;
        off += w;
    }
}

/* Echo one connection until EOF. */
static void echo_conn(long cfd)
{
    unsigned char buf[256];
    for (;;) {
        long n = sys_read(cfd, buf, sizeof(buf));
        if (n <= 0) break;
        write_all(cfd, buf, n);
    }
}

static int mode_echo(int port)
{
    long lfd = listen_on(port, 2);
    if (lfd < 0) { fail("echo-listen"); return 1; }
    long c1 = sys_accept(lfd, (struct tcpaccept_out *)0);
    if (c1 < 3) { fail("echo-accept-1"); return 1; }
    echo_conn(c1);
    sys_close(c1);
    ok("echo-1");
    /* Second sequential connection; the peer reuses
     * the same source port (immediate reuse, no
     * TIME_WAIT on either side). */
    long c2 = sys_accept(lfd, (struct tcpaccept_out *)0);
    if (c2 < 3) { fail("echo-accept-2"); return 1; }
    echo_conn(c2);
    sys_close(c2);
    ok("echo-2");
    /* Third: the peer sends one byte, then RSTs. The
     * byte reads fine; a read after the RST reports
     * the error; a write then returns -1 and raises
     * NO SIGPIPE (pinned mechanics, rule 7). */
    long c3 = sys_accept(lfd, (struct tcpaccept_out *)0);
    if (c3 < 3) { fail("echo-accept-3"); return 1; }
    unsigned char b[8];
    /* The reset frees the slot and discards buffered
     * data, so the byte may or may not be read first
     * depending on the RX race; either way a read must
     * surface the error and the write must return -1
     * (rule 7, no SIGPIPE). */
    long n1 = sys_read(c3, b, sizeof(b));
    long n2 = -2;
    if (n1 == 1) n2 = sys_read(c3, b, sizeof(b));
    long w = sys_write(c3, (const unsigned char *)"y", 1);
    if (w == -1 && (n1 < 0 || n2 < 0)) ok("write-reset");
    else fail("write-reset");
    sys_close(c3);
    sys_close(lfd);
    puts_u("srvtest: done echo\r\n");
    return 0;
}

static int mode_backlog(int port)
{
    long lfd = listen_on(port, 1);
    if (lfd < 0) { fail("backlog-listen"); return 1; }
    puts_u("srvtest: ready backlog\r\n");
    /* Hold A queued for 3 s: while it fills the
     * backlog of 1, the peer's B SYNs must be dropped
     * (the peer asserts B is answered only after
     * this window). */
    sleep_s(3);
    long a = sys_accept(lfd, (struct tcpaccept_out *)0);
    if (a < 3) { fail("backlog-a"); return 1; }
    ok("backlog-a");
    /* B's SYNs were dropped while A filled the
     * backlog of 1; now that A is accepted, the
     * peer's retransmitted SYN completes. */
    long bfd = sys_accept(lfd, (struct tcpaccept_out *)0);
    if (bfd < 3) { fail("backlog-b"); return 1; }
    unsigned char buf[8];
    long n = sys_read(bfd, buf, sizeof(buf));
    if (n == 2) write_all(bfd, buf, n);
    ok("backlog-b");
    sys_close(bfd);
    sys_close(a);
    sys_close(lfd);
    puts_u("srvtest: done backlog\r\n");
    return 0;
}

static int mode_rstq(int port)
{
    long lfd = listen_on(port, 2);
    if (lfd < 0) { fail("rstq-listen"); return 1; }
    puts_u("srvtest: ready rstq\r\n");
    /* Let the peer's connection complete its
     * handshake into the queue, then close the
     * listener without accepting: the queued
     * connection is reset. */
    sleep_s(3);
    sys_close(lfd);
    ok("rstq");
    puts_u("srvtest: done rstq\r\n");
    return 0;
}

static int mode_unread(int port)
{
    long lfd = listen_on(port, 1);
    if (lfd < 0) { fail("unread-listen"); return 1; }
    long c = sys_accept(lfd, (struct tcpaccept_out *)0);
    if (c < 3) { fail("unread-accept"); return 1; }
    /* The peer sends data and FINs; we never read.
     * Closing with unread data must send RST. */
    sleep_s(2);
    sys_close(c);
    sys_close(lfd);
    ok("unread-close");
    puts_u("srvtest: done unread\r\n");
    return 0;
}

void _start(long argc, char **argv)
{
    if (argc >= 3) {
        int port = atoi_u(argv[2]);
        if (argv[1][0] == 'e') mode_echo(port);
        else if (argv[1][0] == 'b') mode_backlog(port);
        else if (argv[1][0] == 'r') mode_rstq(port);
        else if (argv[1][0] == 'u') mode_unread(port);
        else puts_u("srvtest: bad mode\r\n");
    } else {
        puts_u("srvtest: usage\r\n");
    }
    sys_exit(0);
}
