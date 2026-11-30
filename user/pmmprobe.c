/* pmmprobe — sbrk grow/shrink cycler (Phase 20
 * inc.3). Exists so scripts/test_pmmstat.sh can
 * record the free-page baseline across sbrk
 * cycles: each cycle grows the heap by 48 pages
 * and shrinks it back by the same amount. Under
 * today's sys_sbrk the shrink frees nothing and
 * the next grow allocates fresh frames over the
 * same addresses, so each cycle permanently
 * consumes pages — that delta is P3's target,
 * measured here, not fixed. Prints one line per
 * cycle and PMMPROBE DONE at the end. */
#include "../src/lib/syscall.h"

static long slen(const char *s) { long n = 0; while (s[n]) n++; return n; }
static void puts_u(const char *s) { sys_write(1, s, slen(s)); }

#define GROW_PAGES 48
#define CYCLES 4

void _start(long argc, char **argv)
{
    (void)argc; (void)argv;
    for (int i = 0; i < CYCLES; i++) {
        void *old = sys_sbrk(GROW_PAGES * 4096L);
        if (old == (void *)-1) {
            puts_u("pmmprobe: grow failed\n");
            sys_exit(1);
        }
        void *old2 = sys_sbrk(-(GROW_PAGES * 4096L));
        if (old2 == (void *)-1) {
            puts_u("pmmprobe: shrink failed\n");
            sys_exit(1);
        }
        puts_u("pmmprobe: cycle done\n");
    }
    /* Phase 20 inc.4, OOM rollback case: a grow far
     * beyond free memory must fail with the break
     * and the free count unchanged, and a normal
     * grow right after must still work (no
     * double-allocation, no wedged range). */
    {
        struct pmmstat_out o0, o1;
        if (sys_pmmstat(&o0) != 0) { puts_u("pmmprobe: pmmstat failed\n"); sys_exit(1); }
        void *brk0 = sys_sbrk(0);
        void *r = sys_sbrk(300L * 1024 * 1024);
        if (r != (void *)-1) { puts_u("pmmprobe: huge grow did not fail\n"); sys_exit(1); }
        if (sys_sbrk(0) != brk0) { puts_u("pmmprobe: break moved on failed grow\n"); sys_exit(1); }
        if (sys_pmmstat(&o1) != 0) { puts_u("pmmprobe: pmmstat failed\n"); sys_exit(1); }
        if (o1.free_pages != o0.free_pages) { puts_u("pmmprobe: free count moved on failed grow\n"); sys_exit(1); }
        if (sys_sbrk(GROW_PAGES * 4096L) == (void *)-1) { puts_u("pmmprobe: retry grow failed\n"); sys_exit(1); }
        if (sys_sbrk(-(GROW_PAGES * 4096L)) == (void *)-1) { puts_u("pmmprobe: retry shrink failed\n"); sys_exit(1); }
        puts_u("pmmprobe: oom ok\n");
    }
    puts_u("PMMPROBE DONE\n");
    sys_exit(0);
}
