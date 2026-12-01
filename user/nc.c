/* nc.elf - standalone TCP client tool (Phase 20 inc.10).
 * Usage: nc.elf <host> <port>
 *
 * Connects with generic fd calls only (socket/connect/
 * read/write/close), copies fd 0 -> socket until stdin
 * EOF, then socket -> fd 1 until the peer closes, and
 * exits 0. Diagnostics go to fd 2; fd 1 carries only
 * peer bytes, so the tool composes in pipelines:
 *   cat.elf req.txt | nc.elf 192.168.77.1 10032
 *   nc.elf 192.168.77.1 10033 | wc.elf
 * The host may be a dotted quad or a DNS name (resolved
 * with SYS_NSLOOKUP, the adopted DNS-stays-a-syscall
 * exception). No bespoke network syscall is used.
 * Store-and-forward by design: there is no shutdown()
 * in the fd model, so input is sent in full before
 * replies are drained. */
#include "../src/lib/syscall.h"

static long slen(const char *s) { long n = 0; while (s[n]) n++; return n; }
static void puts2(const char *s) { sys_write(2, s, slen(s)); }

static void put_long2(long v)
{
    char tmp[24], buf[24];
    long n = 0, o = 0;
    if (v == 0) tmp[n++] = '0';
    if (v < 0) { puts2("-"); v = -v; }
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

static int write_all(long fd, const void *buf, long n)
{
    const unsigned char *p = (const unsigned char *)buf;
    long off = 0;
    while (off < n) {
        long w = sys_write(fd, p + off, n - off);
        if (w == -2) continue;
        if (w < 0) return -1;
        off += w;
    }
    return 0;
}

void _start(long argc, char **argv)
{
    if (argc != 3) { puts2("nc: usage nc.elf <host> <port>\n"); sys_exit(1); }
    long port = parse_port(argv[2]);
    if (port <= 0) { puts2("nc: bad port\n"); sys_exit(1); }
    unsigned char ip[4];
    if (!parse_ip(argv[1], ip) && sys_nslookup(argv[1], 0, ip) != 0) {
        puts2("nc: cannot resolve host\n"); sys_exit(1);
    }
    long fd = sys_socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 3) { puts2("nc: socket failed\n"); sys_exit(1); }
    struct connect_args ca;
    ca.port = (unsigned short)port;
    if (sys_connect(fd, ip, &ca) != 0) {
        puts2("nc: connect failed\n"); sys_exit(1);
    }
    static unsigned char buf[1024];
    long up = 0, down = 0;
    for (;;) {
        long n = sys_read(0, buf, sizeof buf);
        if (n == -2) continue;
        if (n <= 0) break;
        if (write_all(fd, buf, n) != 0) {
            puts2("nc: write failed\n"); sys_exit(1);
        }
        up += n;
    }
    for (;;) {
        long n = sys_read(fd, buf, sizeof buf);
        if (n == -2) continue;
        if (n <= 0) break;
        if (write_all(1, buf, n) != 0) {
            puts2("nc: stdout failed\n"); sys_exit(1);
        }
        down += n;
    }
    sys_close(fd);
    sys_close(1);
    puts2("nc: done up=");
    put_long2(up);
    puts2(" down=");
    put_long2(down);
    puts2("\n");
    sys_exit(0);
}
