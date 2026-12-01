/* httpget.elf - standalone HTTP/1.0 GET client
 * (Phase 20 inc.10). Usage: httpget.elf <host> <port> <path>
 *
 * The shell has an httpget builtin (host + path, port 80,
 * prints the full response); this is the pipeline-shaped
 * ELF form: it takes an explicit port and writes only
 * the response BODY to fd 1, headers consumed, so counts
 * downstream are the body's:
 *   httpget.elf 192.168.77.1 10031 /x | wc.elf
 * Generic fd calls only on the socket path; the host may
 * be a dotted quad or a DNS name (SYS_NSLOOKUP, the
 * adopted DNS exception). Diagnostics to fd 2. */
#include "../src/lib/syscall.h"

static long slen(const char *s) { long n = 0; while (s[n]) n++; return n; }
static void puts2(const char *s) { sys_write(2, s, slen(s)); }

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
    if (argc != 4) {
        puts2("httpget: usage httpget.elf <host> <port> <path>\n");
        sys_exit(1);
    }
    long port = parse_port(argv[2]);
    if (port <= 0) { puts2("httpget: bad port\n"); sys_exit(1); }
    unsigned char ip[4];
    if (!parse_ip(argv[1], ip) && sys_nslookup(argv[1], 0, ip) != 0) {
        puts2("httpget: cannot resolve host\n"); sys_exit(1);
    }
    long fd = sys_socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 3) { puts2("httpget: socket failed\n"); sys_exit(1); }
    struct connect_args ca;
    ca.port = (unsigned short)port;
    if (sys_connect(fd, ip, &ca) != 0) {
        puts2("httpget: connect failed\n"); sys_exit(1);
    }
    /* Same request shape as the builtin's. */
    static char req[1024];
    long o = 0;
    const char *parts[6];
    parts[0] = "GET ";
    parts[1] = argv[3];
    parts[2] = " HTTP/1.0\r\nHost: ";
    parts[3] = argv[1];
    parts[4] = "\r\n\r\n";
    parts[5] = 0;
    for (int i = 0; parts[i]; i++) {
        const char *p = parts[i];
        while (*p) {
            if (o >= (long)sizeof req) {
                puts2("httpget: request too long\n"); sys_exit(1);
            }
            req[o++] = *p++;
        }
    }
    if (write_all(fd, req, o) != 0) {
        puts2("httpget: send failed\n"); sys_exit(1);
    }
    /* Read to EOF, skipping the header block: scan for
     * the CRLFCRLF terminator across chunk boundaries by
     * tracking the match length in `m`. Body bytes are
     * written to fd 1 as they arrive. */
    static unsigned char buf[1024];
    int m = 0, in_body = 0;
    for (;;) {
        long n = sys_read(fd, buf, sizeof buf);
        if (n == -2) continue;
        if (n < 0) { puts2("httpget: read failed\n"); sys_exit(1); }
        if (n == 0) break;
        if (in_body) {
            if (write_all(1, buf, n) != 0) {
                puts2("httpget: stdout failed\n"); sys_exit(1);
            }
            continue;
        }
        long i = 0;
        while (i < n) {
            unsigned char c = buf[i];
            if ((m == 0 && c == '\r') || (m == 1 && c == '\n')
                || (m == 2 && c == '\r') || (m == 3 && c == '\n')) {
                m++;
                i++;
                if (m == 4) { in_body = 1; break; }
            } else {
                m = (c == '\r') ? 1 : 0;
                i++;
            }
        }
        if (in_body && i < n) {
            if (write_all(1, buf + i, n - i) != 0) {
                puts2("httpget: stdout failed\n"); sys_exit(1);
            }
        }
    }
    sys_close(fd);
    sys_close(1);
    if (!in_body) {
        puts2("httpget: no header terminator\n"); sys_exit(2);
    }
    sys_exit(0);
}
