#ifndef KMEM_H
#define KMEM_H

#include <stdint.h>
#include <stddef.h>

/* opt-004: the kernel's one shared memory-copy
 * primitive (opt-001 finding 2). Before this, every
 * subsystem carried its own hand byte loop
 * (rf_memcpy in ramfs.c, rd_memcpy in ramdisk.c,
 * and a dozen open-coded loops in the packet
 * path). Word-at-a-time where alignment and
 * length allow; byte-exact for every length,
 * including 0. kmemmove is correct for
 * overlapping regions in both directions.
 * Named kmemcpy/kmemmove, not memcpy/memmove,
 * after the tree's prefixed-copy convention and
 * to keep the compiler's builtin pattern-matching
 * out of the implementation. */
void *kmemcpy(void *dst, const void *src, size_t n);
void *kmemmove(void *dst, const void *src, size_t n);

#endif
