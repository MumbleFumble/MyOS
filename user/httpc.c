/* httpc: Phase 20 inc.8 proof tool. Uses ONLY
 * the socket fd calls (sys_socket / sys_connect /
 * sys_read / sys_write / sys_close).
 *
 *   httpc get   one HTTP/1.0 GET against the peer
 *               at 192.168.77.1:9999; the response
 *               is compared byte-exact in-guest.
 *   httpc fill  opens four connections to the
 *               peer's hold port (the whole
 *               tcp_conns table), asserts the
 *               fifth connect fails (table-full,
 *               the tree's named -1), closes one
 *               and asserts a retry succeeds.
 *   httpc idle  connects to the peer's idle port,
 *               writes one segment the peer never
 *               ACKs, then blocks reading the
 *               CONSOLE (no network syscall in
 *               flight); the peer counts the
 *               retransmissions the RX-task driver
 *               fires on its own. Ended by Ctrl-C
 *               from the harness. */
#include "../src/lib/syscall.h"

static const unsigned char PEER_IP[4] = {192, 168, 77, 1};
#define HTTP_PORT 9999
#define HOLD_PORT 10001
#define IDLE_PORT 10002

static int fails;

static unsigned int slen(const char *s)
{
    unsigned int n = 0;
    while (s[n]) n++;
    return n;
}

static void puts_u(const char *s) { sys_write(1, s, slen(s)); }

static void expect(const char *name, int cond)
{
    if (cond) {
        puts_u("httpc: ok ");
        puts_u(name);
        puts_u("\r\n");
    } else {
        puts_u("httpc: FAIL ");
        puts_u(name);
        puts_u("\r\n");
        fails++;
    }
}

static long open_conn(unsigned short port)
{
    long fd = sys_socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 3) return -1;
    struct connect_args ca;
    ca.port = port;
    if (sys_connect(fd, PEER_IP, &ca) != 0) {
        sys_close(fd);
        return -1;
    }
    return fd;
}

static int write_all(long fd, const char *data, unsigned int len)
{
    unsigned int sent = 0;
    while (sent < len) {
        long w = sys_write(fd, data + sent, len - sent);
        if (w <= 0) return -1;
        sent += (unsigned int)w;
    }
    return 0;
}

static int mode_get(void)
{
    static const char *REQ = "GET /idx HTTP/1.0\r\nHost: peer\r\n\r\n";
    static const char *RESP = "HTTP/1.0 200 OK\r\nContent-Length: 5\r\n\r\nhello";
    long fd = sys_socket(AF_INET, SOCK_STREAM, 0);
    expect("get-socket", fd >= 3);
    struct connect_args ca;
    ca.port = HTTP_PORT;
    expect("get-connect", fd >= 3 && sys_connect(fd, PEER_IP, &ca) == 0);
    expect("get-write", write_all(fd, REQ, slen(REQ)) == 0);
    static char buf[256];
    unsigned int total = 0;
    long r;
    while ((r = sys_read(fd, buf + total, sizeof(buf) - total)) > 0)
        total += (unsigned int)r;
    unsigned int elen = slen(RESP);
    int same = (total == elen);
    for (unsigned int i = 0; same && i < elen; i++)
        if (buf[i] != RESP[i]) same = 0;
    expect("get-response", r == 0 && same);
    expect("get-close", sys_close(fd) == 0);
    puts_u("httpc: done get\r\n");
    return fails ? 1 : 0;
}

static int mode_fill(void)
{
    long fds[4];
    int opened = 1;
    for (int i = 0; i < 4; i++) {
        fds[i] = open_conn(HOLD_PORT);
        if (fds[i] < 3) opened = 0;
    }
    expect("fill-4", opened);
    long extra = sys_socket(AF_INET, SOCK_STREAM, 0);
    struct connect_args ca;
    ca.port = HOLD_PORT;
    expect("table-full",
           extra >= 3 && sys_connect(extra, PEER_IP, &ca) == -1);
    if (extra >= 3) sys_close(extra);
    if (fds[0] >= 3) sys_close(fds[0]);
    /* The closed connection's slot frees when its
     * FIN exchange completes (driven by input, not
     * by close itself), so a real program retries:
     * each refused connect aborts cleanly. */
    long again = -1;
    for (long tries = 0; tries < 200000 && again < 3; tries++)
        again = open_conn(HOLD_PORT);
    expect("fill-after-close", again >= 3);
    if (again >= 3) sys_close(again);
    for (int i = 1; i < 4; i++)
        if (fds[i] >= 3) sys_close(fds[i]);
    puts_u("httpc: done fill\r\n");
    return fails ? 1 : 0;
}

static int mode_idle(void)
{
    static const char *DATA = "idle-data-0123456789";
    long fd = open_conn(IDLE_PORT);
    expect("idle-connect", fd >= 3);
    expect("idle-write", fd >= 3 && write_all(fd, DATA, slen(DATA)) == 0);
    puts_u("httpc: ok idle-sent\r\n");
    /* Block on the console: no network syscall is
     * in flight while the retransmits fire. */
    char c;
    sys_read(0, &c, 1);
    sys_close(fd);
    puts_u("httpc: done idle\r\n");
    return fails ? 1 : 0;
}

void _start(long argc, char **argv)
{
    int rc = 1;
    if (argc >= 2 && argv[1][0] == 'g') rc = mode_get();
    else if (argc >= 2 && argv[1][0] == 'f') rc = mode_fill();
    else if (argc >= 2 && argv[1][0] == 'i') rc = mode_idle();
    else puts_u("httpc: usage: httpc get|fill|idle\r\n");
    sys_exit(rc);
}
