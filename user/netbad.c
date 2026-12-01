/* netbad — hostile-pointer probe for the network
 * syscalls (Phase 19 inc.2). Every network handler
 * that takes a user pointer is called with an
 * unmapped pointer and with a kernel-range pointer
 * (0x1000, inside the shared identity map); each
 * must be refused with EFAULT (-3) BEFORE any
 * network action. The no-action half is evidenced
 * with the netstat counters: e1000 tx_frames and
 * the ARP/ICMP/UDP transmit counters must be
 * identical before and after the whole battery —
 * a refused call emits nothing, not even an ARP
 * request. A valid netstat round-trip and a stable
 * pid close the probe; the shell staying alive is
 * proven by the harness typing further commands.
 */
#include "../src/lib/syscall.h"

#define KPTR ((void *)0x1000)
#define UPTR ((void *)0x50000000000UL)

static long slen(const char *s) { long n = 0; while (s[n]) n++; return n; }
static void puts_u(const char *s) { sys_write(1, s, slen(s)); }
static void putnum(long v)
{
    char tmp[24], out[24];
    int i = 0, j = 0;
    if (v == 0) { puts_u("0"); return; }
    if (v < 0) { puts_u("-"); v = -v; }
    while (v) { tmp[i++] = (char)('0' + (v % 10)); v /= 10; }
    while (i) out[j++] = tmp[--i];
    out[j] = 0;
    puts_u(out);
}

static int fails;
static void expect(const char *name, long got, long want)
{
    if (got == want) {
        puts_u("netbad: ok ");
        puts_u(name);
        puts_u("\r\n");
    } else {
        puts_u("netbad: FAIL ");
        puts_u(name);
        puts_u(" got ");
        putnum(got);
        puts_u(" want ");
        putnum(want);
        puts_u("\r\n");
        fails++;
    }
}

void _start(long argc, char **argv)
{
    (void)argc; (void)argv;
    long pid0 = sys_getpid();

    struct netstat_out before, after;
    if (sys_netstat(&before) != 0) {
        puts_u("netbad: FAIL netstat baseline\r\n");
        sys_exit(1);
    }

    static const unsigned char good_ip[4] = {192, 168, 77, 1};
    static const unsigned char good_srv[4] = {192, 168, 77, 1};
    unsigned char out4[4];
    char databuf[64];
    struct tcpecho_args good_args;
    good_args.data = "ping";
    good_args.len = 4;
    good_args.cap = 16;
    good_args.out = databuf;
    struct tcpecho_args bad_data_args = good_args;
    bad_data_args.data = (const char *)KPTR;
    struct tcpecho_args bad_out_args = good_args;
    bad_out_args.out = (char *)KPTR;
    struct tcpecho_args bad_outu_args = good_args;
    bad_outu_args.out = (char *)UPTR;

    expect("netstat-kernel", sys_netstat((struct netstat_out *)KPTR), EFAULT);
    expect("netstat-unmapped", sys_netstat((struct netstat_out *)UPTR), EFAULT);
    expect("ping-kernel", sys_ping((const unsigned char *)KPTR, 1), EFAULT);
    expect("ping-unmapped", sys_ping((const unsigned char *)UPTR, 1), EFAULT);
    expect("dhcp-kernel", sys_dhcp((struct dhcp_out *)KPTR), EFAULT);
    expect("dhcp-unmapped", sys_dhcp((struct dhcp_out *)UPTR), EFAULT);
    expect("nslookup-name-kernel",
           sys_nslookup((const char *)KPTR, 0, out4), EFAULT);
    expect("nslookup-name-unmapped",
           sys_nslookup((const char *)UPTR, 0, out4), EFAULT);
    expect("nslookup-server-kernel",
           sys_nslookup("example.com", (const unsigned char *)KPTR, out4),
           EFAULT);
    expect("nslookup-out-kernel",
           sys_nslookup("example.com", good_srv, (unsigned char *)KPTR),
           EFAULT);
    expect("nslookup-out-unmapped",
           sys_nslookup("example.com", good_srv, (unsigned char *)UPTR),
           EFAULT);
    /* Phase 20 inc.8: SYS_TCPECHO is RETIRED to
     * ENOSYS. Good arguments refuse exactly as
     * bad ones (-1 everywhere, never EFAULT):
     * the refusal is the retirement, not
     * validation. */
    expect("tcpecho-retired-good",
           sys_tcpecho(good_ip, 80, &good_args), -1);
    expect("tcpecho-retired-ip",
           sys_tcpecho((const unsigned char *)KPTR, 80, &good_args), -1);
    expect("tcpecho-retired-args",
           sys_tcpecho(good_ip, 80, (struct tcpecho_args *)UPTR), -1);
    expect("tcpecho-retired-nested",
           sys_tcpecho(good_ip, 80, &bad_data_args), -1);
    /* Phase 20 inc.9: SYS_TCPLISTEN / SYS_TCPACCEPT /
     * SYS_TCPSRV_CLOSE / SYS_TCPSRV_SEND /
     * SYS_TCPSRV_RECV are RETIRED to ENOSYS. Good
     * arguments refuse exactly as bad ones (-1
     * everywhere, never EFAULT). */
    expect("tcplisten-retired", sys_tcplisten(5001), -1);
    expect("tcpaccept-retired-good",
           sys_tcpaccept((struct tcpaccept_out *)databuf), -1);
    expect("tcpaccept-retired-kernel",
           sys_tcpaccept((struct tcpaccept_out *)KPTR), -1);
    expect("tcpsrv-close-retired", sys_tcpsrv_close(), -1);
    expect("tcpsrv-send-retired", sys_tcpsrv_send(databuf, 4), -1);
    expect("tcpsrv-recv-retired", sys_tcpsrv_recv(databuf, 16), -1);

    /* SYS_UDPSEND / SYS_UDPRECV are RETIRED
     * (Phase 20 inc.7): every call returns the
     * ENOSYS shape (-1) unconditionally — with
     * good arguments exactly as with bad ones,
     * which is what makes it a retirement and not
     * a validation change. The stubs remain so
     * this battery can assert it. */
    struct udpsend_args good_sa;
    good_sa.dst_port = 9999;
    good_sa.src_port = 0;
    good_sa.data = "x";
    good_sa.len = 1;
    struct udprecv_args good_ra;
    good_ra.buf = databuf;
    good_ra.cap = 16;
    expect("udpsend-retired-good",
           sys_udpsend(good_ip, &good_sa), -1);
    expect("udpsend-retired-badptr",
           sys_udpsend((const unsigned char *)KPTR, &good_sa), -1);
    expect("udprecv-retired-good",
           sys_udprecv(40001, &good_ra), -1);
    expect("udprecv-retired-badptr",
           sys_udprecv(40001, (struct udprecv_args *)KPTR), -1);

    /* The UDP socket syscalls (Phase 20 inc.7),
     * EFAULT-safe from birth: bad ip, args, nested
     * data and nested buf pointers all refuse
     * before any send, bind or dequeue (the
     * netstat section below proves nothing was
     * emitted; the bind sequence proves the
     * refused calls bound nothing — the good bind
     * still succeeds after them, and the port is
     * released by close). */
    expect("socket-bad-domain", sys_socket(99, SOCK_DGRAM, 0), -1);
    expect("socket-bad-type", sys_socket(AF_INET, 99, 0), -1);
    expect("socket-bad-protocol", sys_socket(AF_INET, SOCK_DGRAM, 99), -1);
    long sfd = sys_socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (sfd >= 3) puts_u("netbad: ok socket-open\r\n");
    else { puts_u("netbad: FAIL socket-open\r\n"); fails++; }
    expect("bind-reserved", sys_bind(sfd, 7), -1);
    expect("bind-zero", sys_bind(sfd, 0), -1);
    expect("bind-good", sys_bind(sfd, 40010), 0);
    expect("bind-again", sys_bind(sfd, 40011), -1);
    long sfd2 = sys_socket(AF_INET, SOCK_DGRAM, 0);
    expect("bind-held", sfd2 >= 3 ? sys_bind(sfd2, 40010) : -99, -1);
    expect("bind-badfd", sys_bind(99, 40012), -1);
    struct sendto_args ssa;
    ssa.dst_port = 9999;
    ssa.data = "x";
    ssa.len = 1;
    struct sendto_args bad_data_ssa = ssa;
    bad_data_ssa.data = KPTR;
    expect("sendto-ip-kernel",
           sys_sendto(sfd, (const unsigned char *)KPTR, &ssa), EFAULT);
    expect("sendto-args-kernel",
           sys_sendto(sfd, good_ip, (struct sendto_args *)KPTR), EFAULT);
    expect("sendto-data-kernel",
           sys_sendto(sfd, good_ip, &bad_data_ssa), EFAULT);
    expect("sendto-notsock", sys_sendto(1, good_ip, &ssa), -1);
    struct recvfrom_args sra;
    sra.buf = databuf;
    sra.cap = 16;
    struct recvfrom_args bad_buf_sra = sra;
    bad_buf_sra.buf = KPTR;
    expect("recvfrom-args-kernel",
           sys_recvfrom(sfd, (struct recvfrom_args *)KPTR), EFAULT);
    expect("recvfrom-buf-kernel",
           sys_recvfrom(sfd, &bad_buf_sra), EFAULT);
    expect("recvfrom-nonblock-empty", sys_recvfrom(sfd, &sra), -2);
    expect("close-releases-port",
           (sys_close(sfd) == 0 && sys_bind(sfd2, 40010) == 0) ? 0 : -1, 0);
    sys_close(sfd2);

    /* SYS_CONNECT + stream fds (Phase 20 inc.8),
     * EFAULT-safe from birth: every refusal below
     * happens before any route lookup, ARP or SYN,
     * so the netstat-quiet section at the end
     * covers them, and the stream fd stays
     * unconnected throughout (its read/write
     * refuse with -1). */
    long tfd = sys_socket(AF_INET, SOCK_STREAM, 0);
    if (tfd >= 3) puts_u("netbad: ok stream-open\r\n");
    else { puts_u("netbad: FAIL stream-open\r\n"); fails++; }
    struct connect_args good_ca;
    good_ca.port = 9999;
    struct connect_args zero_ca;
    zero_ca.port = 0;
    expect("connect-badfd", sys_connect(99, good_ip, &good_ca), -1);
    expect("connect-notstream", sys_connect(1, good_ip, &good_ca), -1);
    expect("connect-ip-kernel",
           sys_connect(tfd, (const unsigned char *)KPTR, &good_ca),
           EFAULT);
    expect("connect-args-kernel",
           sys_connect(tfd, good_ip, (struct connect_args *)KPTR),
           EFAULT);
    expect("connect-args-unmapped",
           sys_connect(tfd, good_ip, (struct connect_args *)UPTR),
           EFAULT);
    expect("connect-zero-port", sys_connect(tfd, good_ip, &zero_ca), -1);
    expect("stream-write-unconnected", sys_write(tfd, "x", 1), -1);
    expect("stream-read-unconnected", sys_read(tfd, databuf, 4), -1);
    if (tfd >= 3) sys_close(tfd);

    /* SYS_LISTEN / SYS_ACCEPT (Phase 20 inc.9),
     * EFAULT-safe from birth: every refusal happens
     * before any slot is claimed or state changes,
     * so the netstat-quiet section covers them. A
     * refused accept allocates no slot; a refused
     * listen changes no state. */
    long tsfd = sys_socket(AF_INET, SOCK_STREAM, 0);
    if (tsfd >= 3) puts_u("netbad: ok listen-open\r\n");
    else { puts_u("netbad: FAIL listen-open\r\n"); fails++; }
    expect("listen-badfd", sys_listen(99, 1), -1);
    expect("listen-notstream", sys_listen(1, 1), -1);
    expect("listen-unbound", sys_listen(tsfd, 1), -1);
    expect("bind-zero", sys_bind(tsfd, 0), -1);
    if (sys_bind(tsfd, 19999) == 0) puts_u("netbad: ok bind-ok\r\n");
    else { puts_u("netbad: FAIL bind-ok\r\n"); fails++; }
    expect("bind-again", sys_bind(tsfd, 19998), -1);
    expect("accept-notlistener", sys_accept(tsfd, 0), -1);
    if (sys_listen(tsfd, 2) == 0) puts_u("netbad: ok listen-ok\r\n");
    else { puts_u("netbad: FAIL listen-ok\r\n"); fails++; }
    expect("listen-again", sys_listen(tsfd, 2), -1);
    expect("accept-out-kernel",
           sys_accept(tsfd, (struct tcpaccept_out *)KPTR), EFAULT);
    expect("accept-out-unmapped",
           sys_accept(tsfd, (struct tcpaccept_out *)UPTR), EFAULT);
    long tnfd = sys_socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (tnfd >= 3 && sys_bind(tnfd, 19998) == 0 && sys_listen(tnfd, 1) == 0)
        expect("accept-nonblock-empty", sys_accept(tnfd, 0), -2);
    else { puts_u("netbad: FAIL accept-nonblock-empty\r\n"); fails++; }
    if (tnfd >= 3) sys_close(tnfd);
    if (tsfd >= 3) sys_close(tsfd);

    /* SYS_DNSQUERY (Phase 19 inc.5), EFAULT-safe
     * from birth: bad name, args and nested out
     * pointers refuse before any resolver state is
     * touched or any packet is sent. */
    struct dnsquery_args good_qa;
    good_qa.qtype = 16;
    good_qa.out = databuf;
    good_qa.cap = 64;
    struct dnsquery_args bad_out_qa = good_qa;
    bad_out_qa.out = (char *)KPTR;
    expect("dnsquery-name-kernel",
           sys_dnsquery((const char *)KPTR, good_ip, &good_qa), EFAULT);
    expect("dnsquery-name-unmapped",
           sys_dnsquery((const char *)UPTR, good_ip, &good_qa), EFAULT);
    expect("dnsquery-args-kernel",
           sys_dnsquery("example.com", good_ip,
                        (struct dnsquery_args *)KPTR), EFAULT);
    expect("dnsquery-out-kernel",
           sys_dnsquery("example.com", good_ip, &bad_out_qa), EFAULT);

    /* The five diagnostic handlers converted in
     * Phase 20 inc.5 (telemetry/pf drains,
     * pfweights, dma_stat, wstat): unmapped,
     * kernel and NULL pointers all return -3,
     * good calls still work, and the state
     * readouts prove the refused calls touched
     * nothing — the weights are byte-identical
     * across the bad calls, and a dma_stat call
     * with one bad pointer among three writes
     * NOTHING to the two good ones (sentinels). */
    static switch_record_t srec[4];
    static pf_record_t prec[4];
    expect("telemetry-drain-unmapped",
           sys_telemetry_drain((switch_record_t *)UPTR, 4), -3);
    expect("telemetry-drain-kernel",
           sys_telemetry_drain((switch_record_t *)KPTR, 4), -3);
    expect("telemetry-drain-null",
           sys_telemetry_drain(0, 4), -3);
    if (sys_telemetry_drain(srec, 4) >= 0)
        puts_u("netbad: ok telemetry-drain-good\r\n");
    else { puts_u("netbad: FAIL telemetry-drain-good\r\n"); fails++; }
    expect("pf-drain-unmapped",
           sys_pf_drain((pf_record_t *)UPTR, 4), -3);
    expect("pf-drain-kernel",
           sys_pf_drain((pf_record_t *)KPTR, 4), -3);
    expect("pf-drain-null",
           sys_pf_drain(0, 4), -3);
    if (sys_pf_drain(prec, 4) >= 0)
        puts_u("netbad: ok pf-drain-good\r\n");
    else { puts_u("netbad: FAIL pf-drain-good\r\n"); fails++; }

    struct pfweights_out w0, w1;
    expect("pfweights-good0", sys_pfweights(0, &w0), 0);
    expect("pfweights-unmapped",
           sys_pfweights(0, (struct pfweights_out *)UPTR), -3);
    expect("pfweights-kernel",
           sys_pfweights(0, (struct pfweights_out *)KPTR), -3);
    expect("pfweights-null", sys_pfweights(0, 0), -3);
    expect("pfweights-good1", sys_pfweights(0, &w1), 0);
    {
        int same = 1;
        for (int i = 0; i < 13; i++)
            if (w0.w[i] != w1.w[i]) same = 0;
        if (w0.pos != w1.pos || w0.neg != w1.neg) same = 0;
        if (same) puts_u("netbad: ok pfweights-quiet\r\n");
        else { puts_u("netbad: FAIL pfweights-quiet\r\n"); fails++; }
    }

    unsigned long sa = 0xA5A5A5A5UL, sb = 0x5A5A5A5AUL,
                  sc = 0xC3C3C3C3UL;
    expect("dmastat-mixed-bad",
           sys_dma_stat(&sa, (unsigned long *)UPTR, &sc), -3);
    if (sa == 0xA5A5A5A5UL && sc == 0xC3C3C3C3UL)
        puts_u("netbad: ok dmastat-writes-nothing\r\n");
    else { puts_u("netbad: FAIL dmastat-writes-nothing\r\n"); fails++; }
    expect("dmastat-kernel",
           sys_dma_stat((unsigned long *)KPTR, &sb, &sc), -3);
    expect("dmastat-null", sys_dma_stat(0, &sb, &sc), -3);
    expect("dmastat-good", sys_dma_stat(&sa, &sb, &sc), 0);
    sa = 0xA5A5A5A5UL; sc = 0xC3C3C3C3UL;
    expect("wstat-mixed-bad",
           sys_wstat(&sa, (unsigned long *)UPTR, &sc), -3);
    if (sa == 0xA5A5A5A5UL && sc == 0xC3C3C3C3UL)
        puts_u("netbad: ok wstat-writes-nothing\r\n");
    else { puts_u("netbad: FAIL wstat-writes-nothing\r\n"); fails++; }
    expect("wstat-kernel",
           sys_wstat((unsigned long *)KPTR, &sb, &sc), -3);
    expect("wstat-null", sys_wstat(0, &sb, &sc), -3);
    expect("wstat-good", sys_wstat(&sa, &sb, &sc), 0);

    /* No refused call emitted a packet: every
     * transmit counter is unchanged. */
    if (sys_netstat(&after) != 0) {
        puts_u("netbad: FAIL netstat after\r\n");
        fails++;
    } else if (after.tx_frames == before.tx_frames
               && after.arp_tx == before.arp_tx
               && after.icmp_tx == before.icmp_tx
               && after.udp_tx == before.udp_tx) {
        puts_u("netbad: quiet\r\n");
    } else {
        puts_u("netbad: FAIL traffic emitted by a refused call\r\n");
        fails++;
    }

    if (sys_getpid() == pid0) puts_u("netbad: pid stable\r\n");
    else { puts_u("netbad: FAIL pid changed\r\n"); fails++; }

    puts_u("netbad: done\r\n");
    sys_exit(fails ? 1 : 0);
}
