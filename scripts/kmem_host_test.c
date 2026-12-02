/* Host test for the kernel memory-copy primitive
 * (src/kernel/sys/kmem.c), in the pattern of
 * scripts/glob_host_test.c and
 * scripts/uaccess_host_test.c: the same source
 * the kernel compiles, driven here against libc
 * and a snapshot reference over alignment, length
 * and overlap sweeps.
 *
 * Build: gcc -std=c11 -Wall -Wextra \
 *          -o /tmp/kmem_host_test scripts/kmem_host_test.c
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

#include "../src/kernel/sys/kmem.c"

static int fails = 0;
static int checks = 0;

static void expect_eq(const uint8_t *a, const uint8_t *b, size_t n,
                      const char *what, long arg)
{
    checks++;
    if (memcmp(a, b, n) != 0) {
        printf("FAIL %s arg=%ld n=%zu\n", what, arg, n);
        fails++;
    }
}

/* Deterministic filler so runs are reproducible. */
static uint32_t rng_state = 0xC0FFEE11u;
static uint8_t rnd(void)
{
    rng_state = rng_state * 1664525u + 1013904223u;
    return (uint8_t)(rng_state >> 24);
}

#define N 600
static uint8_t srcbuf[N + 16], dst_a[N + 16], dst_b[N + 16];

static void test_copy(void)
{
    for (int i = 0; i < N + 16; i++) srcbuf[i] = rnd();
    static const size_t lens[] = {0, 1, 2, 3, 7, 8, 9, 15, 16, 17,
                                  31, 32, 33, 63, 64, 100, 255,
                                  256, 511, 512, 599};
    for (unsigned li = 0; li < sizeof(lens) / sizeof(lens[0]); li++) {
        size_t n = lens[li];
        for (int da = 0; da < 8; da++) {
            for (int sa = 0; sa < 8; sa++) {
                memset(dst_a, 0xA5, sizeof dst_a);
                memset(dst_b, 0xA5, sizeof dst_b);
                void *r = kmemcpy(dst_a + da, srcbuf + sa, n);
                memcpy(dst_b + da, srcbuf + sa, n);
                if (r != dst_a + da) { printf("FAIL ret\n"); fails++; }
                expect_eq(dst_a, dst_b, N, "memcpy sweep", da * 8 + sa);
            }
        }
    }
}

static void test_move(void)
{
    /* One arena, shifted copies in both directions,
     * checked against a snapshot-based reference. */
    static uint8_t arena[N], want[N], snap[N];
    for (int i = 0; i < N; i++) arena[i] = rnd();
    static const int shifts[] = {-40, -17, -8, -3, -1, 0, 1, 3, 8, 17, 40};
    static const size_t lens[] = {0, 1, 5, 8, 9, 33, 64, 200, 400};
    for (unsigned si = 0; si < sizeof(shifts) / sizeof(shifts[0]); si++) {
        for (unsigned li = 0; li < sizeof(lens) / sizeof(lens[0]); li++) {
            int sh = shifts[si];
            size_t n = lens[li];
            int base = 100;
            if (base + sh < 0 || base + sh + (int)n > N) continue;
            memcpy(snap, arena, N);
            memcpy(want, arena, N);
            /* reference: move via the snapshot */
            memcpy(want + base + sh, snap + base, n);
            void *r = kmemmove(arena + base + sh, arena + base, n);
            if (r != arena + base + sh) { printf("FAIL move ret\n"); fails++; }
            expect_eq(arena, want, N, "memmove overlap", sh);
            memcpy(arena, snap, N);   /* restore for the next case */
        }
    }
    /* Non-overlapping memmove equals memcpy. */
    for (int i = 0; i < N + 16; i++) srcbuf[i] = rnd();
    memset(dst_a, 0, sizeof dst_a);
    memset(dst_b, 0, sizeof dst_b);
    kmemmove(dst_a, srcbuf, 300);
    memcpy(dst_b, srcbuf, 300);
    expect_eq(dst_a, dst_b, N, "memmove disjoint", 0);
}

int main(void)
{
    test_copy();
    test_move();
    printf("kmem host test: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
