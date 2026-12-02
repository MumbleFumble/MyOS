#include "kmem.h"

/* Forward copy engine shared by kmemcpy and by
 * kmemmove's dst < src case (where forward order
 * is the safe one). Bytes until the destination
 * is 8-byte aligned, then 64-bit words while at
 * least 8 bytes remain, then the tail bytes.
 * When the source shares the destination's
 * alignment the word phase moves aligned data on
 * both sides; when it does not, the word loads
 * are unaligned, which x86-64 handles and which
 * is still one move per 8 bytes instead of eight
 * byte moves. -mgeneral-regs-only keeps all of
 * this in integer registers. */
static void copy_fwd(uint8_t *d, const uint8_t *s, size_t n)
{
    while (n > 0 && ((uintptr_t)d & 7u)) {
        *d++ = *s++;
        n--;
    }
    while (n >= 8) {
        *(uint64_t *)d = *(const uint64_t *)s;
        d += 8;
        s += 8;
        n -= 8;
    }
    while (n > 0) {
        *d++ = *s++;
        n--;
    }
}

void *kmemcpy(void *dst, const void *src, size_t n)
{
    copy_fwd((uint8_t *)dst, (const uint8_t *)src, n);
    return dst;
}

void *kmemmove(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d == s || n == 0)
        return dst;
    if (d < s) {
        copy_fwd(d, s, n);
    } else {
        /* dst > src: copy backwards from the end
         * so no byte is overwritten before it is
         * read. Byte-wise: no current caller moves
         * backwards, so correctness, not width,
         * is what this path is for. */
        size_t i = n;
        while (i > 0) {
            i--;
            d[i] = s[i];
        }
    }
    return dst;
}
