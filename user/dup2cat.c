/* dup2cat.elf - dup2 composition probe (Phase 20
 * inc.10, proof (c)). Usage: dup2cat.elf <host> <port>
 *
 * Connects with generic fd calls, then sys_dup2's the
 * socket onto fds 0 and 1 (inetd style), closes the
 * original descriptor, and runs a generic stdin ->
 * stdout copy loop that knows nothing about sockets.
 * Whatever the peer sends comes back byte-exact through
 * fd 1 - which is now the socket description - proving
 * a dup2'd socket carries ordinary fd 0/1 traffic.
 * The byte count is reported on fd 2, the one standard
 * descriptor the dup2s leave untouched. */
#include "../src/lib/syscall.h"

static long slen(const char *s) { long n = 0; while (s[n]) n++; return n; }
static void puts2(const char *s) { sys_write(2, s, slen(s)); }

static void put_long2(long v)
{
    char tmp[24], buf[24];
    long n = 0, o = 0;
    if (v == 0) tmp[n++] = '0';
    while (v > 0) { tmp[n++] = (char)('0' + v % 10); v /= 10; }
    while (n > 0) buf[o++] = tmp[--n];
    buf[o] = 0;
    puts2(buf);
}

static int parse_ip(const char *s, unsigned char ip[4])
{
    for (int i = 0; i < 4; i++) {
        if (*s < '0' || *s > '9') return 0;
        long v = 0;
        while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; }
        if (v > 255) return 0;
        ip[i] = (unsigned char)v;
        if (i < 3) { if (*s != '.') return 0; s++; }
    }
    return *s == 0;
}

static long parse_port(const char *s)
{
    if (!*s) return -1;
    long v = 0;
    while (*s) {
        if (*s < '0' || *s > '9') return -1;
        v = v * 10 + (*s - '0');
        if (v > 65535) return -1;
        s++;
    }
    return v;
}

void _start(long argc, char **argv)
{
    if (argc != 3) {
        puts2("dup2cat: usage dup2cat.elf <host> <port>\n");
        sys_exit(1);
    }
    long port = parse_port(argv[2]);
    if (port <= 0) { puts2("dup2cat: bad port\n"); sys_exit(1); }
    unsigned char ip[4];
    if (!parse_ip(argv[1], ip) && sys_nslookup(argv[1], 0, ip) != 0) {
        puts2("dup2cat: cannot resolve host\n"); sys_exit(1);
    }
    long fd = sys_socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 3) { puts2("dup2cat: socket failed\n"); sys_exit(1); }
    struct connect_args ca;
    ca.port = (unsigned short)port;
    if (sys_connect(fd, ip, &ca) != 0) {
        puts2("dup2cat: connect failed\n"); sys_exit(1);
    }
    if (sys_dup2(fd, 0) != 0 || sys_dup2(fd, 1) != 1) {
        puts2("dup2cat: dup2 failed\n"); sys_exit(1);
    }
    sys_close(fd);
    /* Generic copy loop: fds 0 and 1 only, no socket
     * knowledge below this line. */
    static unsigned char buf[512];
    long total = 0;
    for (;;) {
        long n = sys_read(0, buf, sizeof buf);
        if (n == -2) continue;
        if (n <= 0) break;
        long off = 0;
        while (off < n) {
            long w = sys_write(1, buf + off, n - off);
            if (w == -2) continue;
            if (w < 0) { puts2("dup2cat: write failed\n"); sys_exit(1); }
            off += w;
        }
        total += n;
    }
    puts2("dup2cat: ok ");
    put_long2(total);
    puts2("\n");
    sys_exit(0);
}
