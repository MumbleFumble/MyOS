/* dnsqtest — SYS_DNSQUERY contract probe (Phase 19
 * inc.5). Talks to scripts/dns_str_peer.py at
 * 192.168.77.1 and checks the return contract
 * directly at the syscall:
 *  - unsupported qtypes (AAAA 28, and A 1 — A
 *    stays on SYS_NSLOOKUP) return -1 (the peer
 *    asserts no such query was ever sent);
 *  - a TXT success returns the exact length and
 *    bytes;
 *  - a result that does not fit cap returns -1
 *    and leaves the caller buffer untouched;
 *  - NXDOMAIN returns -4 and NODATA-for-type
 *    returns -5.
 * Prints one "dnsqtest: ok <name>" line per check
 * and DNSQTEST DONE at the end. */
#include "../src/lib/syscall.h"

static long slen(const char *s) { long n = 0; while (s[n]) n++; return n; }
static void puts_u(const char *s) { sys_write(1, s, slen(s)); }
static int seq(const char *a, const char *b)
{
    int i = 0;
    while (a[i] && a[i] == b[i]) i++;
    return a[i] == b[i];
}

static int fails;
static void expect(const char *name, int ok)
{
    if (ok) { puts_u("dnsqtest: ok "); puts_u(name); puts_u("\r\n"); }
    else { puts_u("dnsqtest: FAIL "); puts_u(name); puts_u("\r\n"); fails++; }
}

static const unsigned char SERVER[4] = {192, 168, 77, 1};
static char buf[512];

static long query(const char *name, long qtype, long cap)
{
    struct dnsquery_args a;
    a.qtype = qtype;
    a.out = buf;
    a.cap = cap;
    return sys_dnsquery(name, SERVER, &a);
}

void _start(long argc, char **argv)
{
    (void)argc; (void)argv;

    expect("qtype-aaaa-refused", query("quad.example.com", 28, 512) == -1);
    expect("qtype-a-refused", query("quad.example.com", 1, 512) == -1);

    long r = query("cap.example.com", 16, 512);
    expect("txt-length", r == 21 && seq(buf, "a-longer-probe-string"));

    for (int i = 0; i < 16; i++) buf[i] = 'X';
    r = query("cap.example.com", 16, 8);
    int untouched = 1;
    for (int i = 0; i < 16; i++) if (buf[i] != 'X') untouched = 0;
    expect("cap-overflow-writes-nothing", r == -1 && untouched);

    expect("nxdomain-minus4", query("gone.example.com", 16, 512) == -4);
    expect("nodata-minus5", query("nodata.example.com", 16, 512) == -5);
    /* Last: tells the peer the probe is finished
     * (it exits only after this query). */
    expect("done", query("done.example.com", 16, 512) == 4);

    puts_u("DNSQTEST DONE\r\n");
    sys_exit(fails ? 1 : 0);
}
