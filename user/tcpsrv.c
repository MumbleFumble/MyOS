/* tcpsrv - standalone TCP echo server probe
 * (Phase 20 inc.6). The shell's tcpechosrv is a
 * builtin: it runs in the shell's own task, so the
 * Phase 18 Ctrl-C path (SIGINT to the foreground
 * group, setter excluded) can never kill it
 * mid-service. This ELF is the same listen / accept
 * / echo / close sequence through the lib stubs in
 * its OWN task, so scripts/test_tcpidle.sh can kill
 * it with Ctrl-C while it sits in a blocking read
 * and watch the orphaned half-open slot's SYN-ACKs
 * keep retransmitting from the RX task alone.
 * (Phase 20 inc.9: ported to fd calls.)
 * Usage: tcpsrv.elf <port> */
#include "../src/lib/syscall.h"

static long slen(const char *s) { long n = 0; while (s[n]) n++; return n; }
static void puts_u(const char *s) { sys_write(1, s, slen(s)); }

static void put_ip(const unsigned char *ip)
{
    char buf[8];
    for (int i = 0; i < 4; i++) {
        long v = ip[i], n = 0;
        char tmp[4];
        if (v == 0) tmp[n++] = '0';
        while (v > 0) { tmp[n++] = (char)('0' + v % 10); v /= 10; }
        long o = 0;
        while (n > 0) buf[o++] = tmp[--n];
        buf[o] = 0;
        puts_u(buf);
        if (i < 3) puts_u(".");
    }
}

static void put_long(long v)
{
    char tmp[24], buf[24];
    long n = 0, o = 0;
    if (v == 0) tmp[n++] = '0';
    while (v > 0) { tmp[n++] = (char)('0' + v % 10); v /= 10; }
    while (n > 0) buf[o++] = tmp[--n];
    buf[o] = 0;
    puts_u(buf);
}

void _start(long argc, char **argv)
{
    if (argc < 2) { puts_u("tcpsrv: usage tcpsrv.elf <port>\n"); sys_exit(1); }
    long port = 0;
    const char *p = argv[1];
    while (*p >= '0' && *p <= '9') { port = port * 10 + (*p - '0'); p++; }
    if (port == 0 || port > 65535) { puts_u("tcpsrv: bad port\n"); sys_exit(1); }
    long lfd = sys_socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 3 || sys_bind(lfd, port) != 0
        || sys_listen(lfd, 4) != 0) {
        puts_u("tcpsrv: listen failed\n"); sys_exit(1);
    }
    struct tcpaccept_out o;
    long cfd = sys_accept(lfd, &o);
    if (cfd < 3) {
        sys_close(lfd);
        puts_u("tcpsrv: accept timed out\n");
        sys_exit(1);
    }
    puts_u("tcpsrv: accepted ");
    put_ip(o.ip);
    puts_u(":");
    put_long(o.port);
    puts_u("\n");
    static unsigned char ebuf[512];
    for (;;) {
        long n = sys_read(cfd, ebuf, 512);
        if (n <= 0) break;
        long off = 0;
        while (off < n) {
            long w = sys_write(cfd, ebuf + off, n - off);
            if (w < 0) break;
            off += w;
        }
        if (off < n) break;
    }
    sys_close(cfd);
    sys_close(lfd);
    puts_u("tcpsrv: closed\n");
    sys_exit(0);
}
