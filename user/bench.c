/* bench.elf - benchmark harness guest side (Phase opt-002).
 *
 * A measurement tool, not a test: each subcommand runs
 * one metric from the adopted list and prints ONE
 * result line. Guest-side timings use the caller's
 * own scheduler telemetry (total_ticks, PIT 100 Hz)
 * via sys_telemetry, the bench_cpu.c idiom; loops
 * scale adaptively until the tick delta is large
 * enough to read. Host-side timings (boot, FS wall,
 * network rates) are measured by scripts/bench.sh
 * and scripts/bench_peer.py.
 *
 *   bench.elf pid            syscall round-trip
 *   bench.elf pipe           pipe write+read throughput
 *   bench.elf fs             create/write/sync x50 files
 *   bench.elf udp <ip> <pt>  UDP sink rate (to the peer)
 *   bench.elf tcp <ip> <pt>  TCP stream rate (to the peer)
 *   bench.elf sendto <ip> <pt>   UDP sendto rate (opt-007)
 *   bench.elf tcprecv <ip> <pt>  TCP recv, small reads (opt-007)
 *
 * Every subcommand prints "BENCH <name> begin" first
 * (the host driver's wall-clock start marker) and a
 * "BENCH <name> ... " result line last.
 */
#include "../src/lib/syscall.h"

static long slen(const char *s) { long n = 0; while (s[n]) n++; return n; }
static void puts_u(const char *s) { sys_write(1, s, slen(s)); }
static void putn(long v)
{
    char b[24];
    int i = 0;
    if (v < 0) { puts_u("-"); v = -v; }
    if (v == 0) { puts_u("0"); return; }
    while (v > 0) { b[i++] = (char)('0' + (v % 10)); v /= 10; }
    while (i > 0) { char c[2] = { b[--i], 0 }; puts_u(c); }
}
static int streq(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
static long parse_u(const char *s)
{
    long v = 0;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; }
    return v;
}
static int parse_ip(const char *s, unsigned char ip[4])
{
    for (int k = 0; k < 4; k++) {
        if (*s < '0' || *s > '9') return -1;
        long v = 0;
        while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; }
        if (v > 255) return -1;
        ip[k] = (unsigned char)v;
        if (k < 3) { if (*s != '.') return -1; s++; }
    }
    return *s == 0 ? 0 : -1;
}

/* This task's total_ticks (RUNNING ticks) via telemetry. */
static long own_ticks(void)
{
    task_stat_t stats[32];
    long n = sys_telemetry(stats, 32);
    long me = sys_getpid();
    for (long i = 0; i < n; i++)
        if ((long)stats[i].pid == me)
            return (long)stats[i].total_ticks;
    return -1;
}

static int bench_pid(void)
{
    puts_u("BENCH pid begin\r\n");
    long n = 10000, dt = 0;
    for (;;) {
        long t0 = own_ticks();
        for (long i = 0; i < n; i++) sys_getpid();
        long t1 = own_ticks();
        dt = t1 - t0;
        if (dt >= 50 || n >= 2560000) break;
        n *= 4;
    }
    puts_u("BENCH pid iters="); putn(n);
    puts_u(" ticks="); putn(dt); puts_u("\r\n");
    return 0;
}

static unsigned char pbuf[1024];

static int bench_pipe(void)
{
    puts_u("BENCH pipe begin\r\n");
    long fds[2];
    if (sys_pipe(fds) != 0) { puts_u("BENCH pipe FAIL pipe\r\n"); return 1; }
    for (int i = 0; i < 1024; i++) pbuf[i] = (unsigned char)(i & 0xFF);
    long t0 = own_ticks();
    long reps = 0, bytes = 0;
    for (;;) {
        /* One rep: 64 KB through the pipe in 1 KB
         * chunks, each chunk read back before the
         * next is written (the ring holds 1024 B). */
        for (int c = 0; c < 64; c++) {
            long off = 0;
            while (off < 1024) {
                long w = sys_write(fds[1], pbuf + off, 1024 - off);
                if (w > 0) { off += w; continue; }
                /* Full (EWOULDBLOCK): drain, then retry. */
                char tmp[1024];
                long r = sys_read(fds[0], tmp, 1024);
                if (r > 0) bytes += r;
            }
            long got = 0;
            while (got < 1024) {
                long r = sys_read(fds[0], pbuf, 1024 - got);
                if (r > 0) { got += r; bytes += r; }
            }
        }
        reps++;
        long dt = own_ticks() - t0;
        if (dt >= 50 || reps >= 400) {
            puts_u("BENCH pipe bytes="); putn(bytes);
            puts_u(" reps="); putn(reps);
            puts_u(" ticks="); putn(dt); puts_u("\r\n");
            break;
        }
    }
    sys_close(fds[0]);
    sys_close(fds[1]);
    return 0;
}

static unsigned char fbuf[4096];

static int bench_fs(void)
{
    /* 50 create/write/sync operations of 4 KB each.
     * The pool is 10 names x 5 rounds, not 50 names:
     * DISKFS_MAX_FILES is 64 and a fresh image
     * already carries ~45 system files whose table
     * slots are never recycled in a session, so 50
     * simultaneously distinct new files cannot
     * exist in this tree. Round 1 creates the 10
     * files; rounds 2-5 re-create (truncate) them,
     * which takes diskfs_create's existing-name
     * path (rollback/tombstone + fresh record). */
    puts_u("BENCH fs begin\r\n");
    for (int i = 0; i < 4096; i++) fbuf[i] = (unsigned char)(i & 0xFF);
    long t0 = own_ticks();
    for (int op = 0; op < 50; op++) {
        int i = op % 10;
        char name[12] = "benchf00";
        name[6] = (char)('0' + (i / 10) % 10);
        name[7] = (char)('0' + i % 10);
        name[8] = 0;
        long fd = sys_fcreate(name);
        if (fd < 0) { puts_u("BENCH fs FAIL create\r\n"); return 1; }
        long off = 0;
        while (off < 4096) {
            long w = sys_write(fd, fbuf + off, 4096 - off);
            if (w <= 0) { puts_u("BENCH fs FAIL write\r\n"); return 1; }
            off += w;
        }
        sys_close(fd);
        /* The tree has no fsync syscall; bcache_sync
         * is its durability op (named honestly). */
        sys_bcache_sync();
    }
    long dt = own_ticks() - t0;
    puts_u("BENCH fs ops=50 files=10 bytes=204800 ticks="); putn(dt);
    puts_u("\r\n");
    return 0;
}

#define UDP_N 2000
#define UDP_LEN 1024
static unsigned char ubuf[UDP_LEN];

static int bench_udp(const char *ips, const char *ports)
{
    unsigned char ip[4];
    long port = parse_u(ports);
    if (parse_ip(ips, ip) != 0 || port <= 0 || port > 65535) {
        puts_u("BENCH udp FAIL args\r\n");
        return 1;
    }
    puts_u("BENCH udp begin\r\n");
    long fd = sys_socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { puts_u("BENCH udp FAIL socket\r\n"); return 1; }
    for (int i = 0; i < UDP_LEN; i++) ubuf[i] = (unsigned char)(i & 0xFF);
    struct sendto_args a;
    a.data = ubuf;
    a.len = UDP_LEN;
    a.dst_port = (unsigned short)port;
    long t0 = own_ticks();
    for (int i = 0; i < UDP_N; i++) {
        if (sys_sendto(fd, ip, &a) != UDP_LEN) {
            puts_u("BENCH udp FAIL sendto\r\n");
            return 1;
        }
    }
    long dt = own_ticks() - t0;
    sys_close(fd);
    puts_u("BENCH udp sent="); putn(UDP_N);
    puts_u(" bytes="); putn((long)UDP_N * UDP_LEN);
    puts_u(" ticks="); putn(dt); puts_u("\r\n");
    return 0;
}

#define TCP_TOTAL 262144
static unsigned char tbuf[4096];

static int bench_tcp(const char *ips, const char *ports)
{
    unsigned char ip[4];
    long port = parse_u(ports);
    if (parse_ip(ips, ip) != 0 || port <= 0 || port > 65535) {
        puts_u("BENCH tcp FAIL args\r\n");
        return 1;
    }
    puts_u("BENCH tcp begin\r\n");
    long fd = sys_socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { puts_u("BENCH tcp FAIL socket\r\n"); return 1; }
    struct connect_args ca;
    ca.port = (unsigned short)port;
    if (sys_connect(fd, ip, &ca) != 0) {
        puts_u("BENCH tcp FAIL connect\r\n");
        return 1;
    }
    for (int i = 0; i < 4096; i++) tbuf[i] = (unsigned char)(i & 0xFF);
    long t0 = own_ticks();
    long sent = 0;
    while (sent < TCP_TOTAL) {
        long w = sys_write(fd, tbuf, 4096);
        if (w <= 0) { puts_u("BENCH tcp FAIL write\r\n"); return 1; }
        sent += w;
    }
    long dt = own_ticks() - t0;
    sys_close(fd);
    puts_u("BENCH tcp sent="); putn(sent);
    puts_u(" ticks="); putn(dt); puts_u("\r\n");
    return 0;
}

/* Metric B (opt-007, gates opt-001 finding 8):
 * SENDTO_N datagrams of SENDTO_LEN bytes back to
 * back through sys_sendto, then one 8-byte
 * terminator datagram carrying the claimed count
 * ("BEND" + count, big-endian). The peer counts
 * the timed datagrams itself and reports counted
 * vs claimed; bench.sh drops any run where they
 * differ, so dropped datagrams cannot read as
 * fast. Guest ticks are recorded; the rate is
 * host-measured at the peer, like udp. */
#define SENDTO_N 20000
#define SENDTO_LEN 512
static unsigned char sbuf[SENDTO_LEN];

static int bench_sendto(const char *ips, const char *ports)
{
    unsigned char ip[4];
    long port = parse_u(ports);
    if (parse_ip(ips, ip) != 0 || port <= 0 || port > 65535) {
        puts_u("BENCH sendto FAIL args\r\n");
        return 1;
    }
    puts_u("BENCH sendto begin\r\n");
    long fd = sys_socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { puts_u("BENCH sendto FAIL socket\r\n"); return 1; }
    for (int i = 0; i < SENDTO_LEN; i++) sbuf[i] = (unsigned char)(i & 0xFF);
    struct sendto_args a;
    a.data = sbuf;
    a.len = SENDTO_LEN;
    a.dst_port = (unsigned short)port;
    long t0 = own_ticks();
    for (long i = 0; i < SENDTO_N; i++) {
        if (sys_sendto(fd, ip, &a) != SENDTO_LEN) {
            puts_u("BENCH sendto FAIL sendto\r\n");
            return 1;
        }
    }
    long dt = own_ticks() - t0;
    unsigned char term[8];
    term[0] = 'B'; term[1] = 'E'; term[2] = 'N'; term[3] = 'D';
    term[4] = (unsigned char)((SENDTO_N >> 24) & 0xFF);
    term[5] = (unsigned char)((SENDTO_N >> 16) & 0xFF);
    term[6] = (unsigned char)((SENDTO_N >> 8) & 0xFF);
    term[7] = (unsigned char)(SENDTO_N & 0xFF);
    a.data = term;
    a.len = 8;
    sys_sendto(fd, ip, &a);
    sys_close(fd);
    puts_u("BENCH sendto sent="); putn(SENDTO_N);
    puts_u(" len="); putn(SENDTO_LEN);
    puts_u(" ticks="); putn(dt); puts_u("\r\n");
    return 0;
}

/* Metric A (opt-007, gates opt-001 finding 4):
 * the peer streams RECV_TOTAL bytes of the known
 * pattern (byte k = k & 0xFF); the guest reads
 * with RECV_READ-byte reads. TCP_RX_CAP is 2048,
 * so on a full window each 64-byte read leaves a
 * 1984-byte remainder for tcp_conn_recv to shift:
 * the shift, not the copy-out, dominates the
 * per-read cost, which is the audit's evidence
 * shape. Every byte is verified against the
 * pattern and the total is exact, so a short or
 * corrupted stream cannot read as fast. The
 * rate is host-measured at the peer (first
 * payload to final ACK): the peer sends only as
 * fast as this guest's window opens, so the span
 * prices the guest's per-read cost. The guest's
 * own telemetry ticks are printed as a diagnostic
 * only - they read ~0 because the reader blocks
 * on the socket rather than running. Connect is
 * outside the timed span. */
#define RECV_TOTAL 262144
#define RECV_READ 64
static unsigned char rbuf[RECV_READ];

static int bench_tcprecv(const char *ips, const char *ports)
{
    unsigned char ip[4];
    long port = parse_u(ports);
    if (parse_ip(ips, ip) != 0 || port <= 0 || port > 65535) {
        puts_u("BENCH tcprecv FAIL args\r\n");
        return 1;
    }
    puts_u("BENCH tcprecv begin\r\n");
    long fd = sys_socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { puts_u("BENCH tcprecv FAIL socket\r\n"); return 1; }
    struct connect_args ca;
    ca.port = (unsigned short)port;
    if (sys_connect(fd, ip, &ca) != 0) {
        puts_u("BENCH tcprecv FAIL connect\r\n");
        return 1;
    }
    long t0 = own_ticks();
    long got = 0;
    while (got < RECV_TOTAL) {
        long r = sys_read(fd, rbuf, RECV_READ);
        if (r <= 0) { puts_u("BENCH tcprecv FAIL eof\r\n"); return 1; }
        for (long i = 0; i < r; i++) {
            if (rbuf[i] != (unsigned char)((got + i) & 0xFF)) {
                puts_u("BENCH tcprecv FAIL verify\r\n");
                return 1;
            }
        }
        got += r;
    }
    long dt = own_ticks() - t0;
    sys_close(fd);
    puts_u("BENCH tcprecv bytes="); putn(got);
    puts_u(" read="); putn(RECV_READ);
    puts_u(" ticks="); putn(dt); puts_u("\r\n");
    return 0;
}

void _start(long argc, char **argv)
{
    int rc = 1;
    if (argc >= 2 && streq(argv[1], "pid"))       rc = bench_pid();
    else if (argc >= 2 && streq(argv[1], "pipe")) rc = bench_pipe();
    else if (argc >= 2 && streq(argv[1], "fs"))   rc = bench_fs();
    else if (argc >= 4 && streq(argv[1], "udp"))  rc = bench_udp(argv[2], argv[3]);
    else if (argc >= 4 && streq(argv[1], "tcp"))  rc = bench_tcp(argv[2], argv[3]);
    else if (argc >= 4 && streq(argv[1], "sendto"))  rc = bench_sendto(argv[2], argv[3]);
    else if (argc >= 4 && streq(argv[1], "tcprecv")) rc = bench_tcprecv(argv[2], argv[3]);
    else puts_u("BENCH usage: bench.elf pid|pipe|fs|udp <ip> <port>|tcp <ip> <port>|sendto <ip> <port>|tcprecv <ip> <port>\r\n");
    sys_exit(rc);
}
