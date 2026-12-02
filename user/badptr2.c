/* badptr2 — hostile-pointer probe for the seven
 * Phase 21 inc.2 converted diagnostic handlers
 * (time, telemetry, io_drain, access_drain,
 * bcache_stat, raw_sector, df). Each is called
 * with NULL and kernel-range / unmapped pointers;
 * each must be refused (EFAULT -3 where the
 * handler has no -1 arg path of its own, else
 * the standing -1 for its NULL/arg checks, then
 * EFAULT for a bad range) BEFORE any side
 * effect: a refused call writes nothing (proved
 * with sentinels), clears nothing (the drains:
 * a good drain after a refused one still finds
 * the records generated before it), and touches
 * no sector (raw_sector: a refused write leaves
 * the scratch sector byte-identical). Success
 * paths are exercised after the refusals and
 * must behave exactly as before. */
#include "../src/lib/syscall.h"

#define KPTR ((void *)0x1000)
#define UPTR ((void *)0x50000000000UL)
#define EFAULT (-3L)
#define SENT 0xA5A5A5A5A5A5A5A5UL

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
        puts_u("badptr2: ok ");
        puts_u(name);
        puts_u("\r\n");
    } else {
        puts_u("badptr2: FAIL ");
        puts_u(name);
        puts_u(" got ");
        putnum(got);
        puts_u(" want ");
        putnum(want);
        puts_u("\r\n");
        fails++;
    }
}
static void expect_pos(const char *name, long got)
{
    expect(name, got > 0 ? 1 : 0, 1);
}
static void expect_mem(const char *name, const unsigned char *a,
                       const unsigned char *b, long n)
{
    long i;
    for (i = 0; i < n; i++)
        if (a[i] != b[i]) { expect(name, 0, 1); return; }
    expect(name, 1, 1);
}

/* Generate fresh io + bcache-access records:
 * valid raw-sector reads go through bcache and
 * the ATA layer, which is what both traces log. */
static void generate_records(void)
{
    static unsigned char buf[512];
    for (long i = 0; i < 4; i++)
        sys_raw_sector(i, buf, 0);
}

void _start(long argc, char **argv)
{
    (void)argc; (void)argv;
    long pid0 = sys_getpid();

    /* --- sys_time: no -1 path of its own; NULL
     * and bad ranges are EFAULT. --- */
    sys_time_t tm;
    expect("time-null", sys_time((sys_time_t *)0), EFAULT);
    expect("time-kernel", sys_time((sys_time_t *)KPTR), EFAULT);
    expect("time-unmapped", sys_time((sys_time_t *)UPTR), EFAULT);
    expect("time-good", sys_time(&tm), 0);

    /* --- sys_telemetry --- */
    static task_stat_t tbuf[32];
    expect("telemetry-null", sys_telemetry((task_stat_t *)0, 4), -1);
    expect("telemetry-kernel", sys_telemetry((task_stat_t *)KPTR, 4), EFAULT);
    expect_pos("telemetry-good", sys_telemetry(tbuf, 32));

    /* --- sys_bcache_stat: all-or-nothing --- */
    unsigned long hv, mv, dv;
    expect("bcache-null", sys_bcache_stat((unsigned long *)0, &mv, (unsigned long *)0), -1);
    hv = mv = dv = SENT;
    expect("bcache-kernel-hits", sys_bcache_stat((unsigned long *)KPTR, &mv, &dv), EFAULT);
    expect("bcache-kh-misses-untouched", (long)mv, (long)SENT);
    expect("bcache-kh-dirty-untouched", (long)dv, (long)SENT);
    hv = mv = dv = SENT;
    expect("bcache-kernel-misses", sys_bcache_stat(&hv, (unsigned long *)KPTR, &dv), EFAULT);
    expect("bcache-km-hits-untouched", (long)hv, (long)SENT);
    hv = mv = dv = SENT;
    expect("bcache-kernel-dirty", sys_bcache_stat(&hv, &mv, (unsigned long *)KPTR), EFAULT);
    expect("bcache-kd-hits-untouched", (long)hv, (long)SENT);
    expect("bcache-kd-misses-untouched", (long)mv, (long)SENT);
    expect("bcache-good", sys_bcache_stat(&hv, &mv, &dv), 0);

    /* --- sys_raw_sector --- */
    static unsigned char sa[512], sb[512], pat[512];
    expect("raw-null", sys_raw_sector(0, (void *)0, 0), -1);
    expect("raw-kernel-read", sys_raw_sector(0, KPTR, 0), EFAULT);
    expect("raw-kernel-write", sys_raw_sector(0, KPTR, 1), EFAULT);
    for (long i = 0; i < 512; i++) pat[i] = (unsigned char)(i * 7 + 3);
    expect("raw-write-good", sys_raw_sector(1, pat, 1), 0);
    expect("raw-read-good", sys_raw_sector(1, sb, 0), 0);
    expect_mem("raw-roundtrip", pat, sb, 512);
    expect("raw-untouched-read1", sys_raw_sector(0, sa, 0), 0);
    expect("raw-untouched-write", sys_raw_sector(0, KPTR, 1), EFAULT);
    expect("raw-untouched-read2", sys_raw_sector(0, sb, 0), 0);
    expect_mem("raw-sector-untouched", sa, sb, 512);

    /* --- sys_io_drain: a refused call clears
     * nothing. --- */
    static io_record_t ibuf[64];
    expect("io-null", sys_io_drain((io_record_t *)0, 16), -1);
    expect("io-kernel", sys_io_drain((io_record_t *)KPTR, 16), EFAULT);
    sys_io_drain(ibuf, 64);
    generate_records();
    expect("io-refused", sys_io_drain((io_record_t *)KPTR, 16), EFAULT);
    expect_pos("io-clears-nothing", sys_io_drain(ibuf, 64));

    /* --- sys_access_drain: same shape. --- */
    static access_record_t abuf[64];
    expect("access-null", sys_access_drain((access_record_t *)0, 16), -1);
    expect("access-kernel", sys_access_drain((access_record_t *)KPTR, 16), EFAULT);
    sys_access_drain(abuf, 64);
    generate_records();
    expect("access-refused", sys_access_drain((access_record_t *)KPTR, 16), EFAULT);
    expect_pos("access-clears-nothing", sys_access_drain(abuf, 64));

    /* --- sys_df --- */
    struct df_out df;
    expect("df-null", sys_df((struct df_out *)0), -1);
    expect("df-kernel", sys_df((struct df_out *)KPTR), EFAULT);
    expect("df-good", sys_df(&df), 0);
    expect_pos("df-cap", (long)df.cap_sectors);

    expect("pid-stable", sys_getpid(), pid0);
    puts_u("badptr2: done\r\n");
    sys_exit(fails ? 1 : 0);
}
