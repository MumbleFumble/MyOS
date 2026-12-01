#include "pmm.h"

#define PAGE_SIZE 4096
#define MAX_PHYS_MEM (256 * 1024 * 1024) /* 256 MiB cap for now */
#define MAX_FRAMES (MAX_PHYS_MEM / PAGE_SIZE)

static uint32_t bitmap[MAX_FRAMES / 32];
static uint32_t total_frames;

static void bitmap_set(uint32_t frame)
{
    bitmap[frame / 32] |= (1u << (frame % 32));
}

static void bitmap_clear(uint32_t frame)
{
    bitmap[frame / 32] &= ~(1u << (frame % 32));
}

static int bitmap_test(uint32_t frame)
{
    return (bitmap[frame / 32] >> (frame % 32)) & 1u;
}

void pmm_init(struct memory_map *memmap)
{
    for (uint32_t i = 0; i < MAX_FRAMES / 32; ++i)
        bitmap[i] = 0xFFFFFFFFu;

    uint64_t max_addr = 0;
    for (uint32_t i = 0; i < memmap->region_count; ++i)
    {
        if (memmap->regions[i].type == 1)
        {
            uint64_t end = memmap->regions[i].base + memmap->regions[i].length;
            if (end > max_addr)
                max_addr = end;
        }
    }

    if (max_addr > MAX_PHYS_MEM)
        max_addr = MAX_PHYS_MEM;

    total_frames = (uint32_t)(max_addr / PAGE_SIZE);

    for (uint32_t i = 0; i < total_frames; ++i)
        bitmap_clear(i);

    for (uint32_t i = 0; i < memmap->region_count; ++i)
    {
        if (memmap->regions[i].type != 1)
        {
            uint64_t start = memmap->regions[i].base / PAGE_SIZE;
            uint64_t end = (memmap->regions[i].base + memmap->regions[i].length + PAGE_SIZE - 1) / PAGE_SIZE;
            if (end > total_frames)
                end = total_frames;
            for (uint64_t f = start; f < end; ++f)
                bitmap_set((uint32_t)f);
        }
    }

    /*
     * Reserve the first 16MB entirely.
     * This covers the kernel binary, VGA, BIOS ROM, the kernel heap
     * (4–12MB), boot page tables, and the initial stack — all of which
     * live in the identity-mapped region set up by boot.S.
     * PMM will hand out frames starting at 16MB (physical 0x1000000).
     */
    uint32_t reserve_end = (16u * 1024u * 1024u) / PAGE_SIZE; /* 4096 frames */
    if (reserve_end > total_frames)
        reserve_end = total_frames;
    for (uint32_t f = 0; f < reserve_end; ++f)
        bitmap_set(f);
}

uint64_t pmm_alloc_page(void)
{
    /* opt-003: word-level scan (opt-001 finding 1).
     * The bitmap stays the only source of truth:
     * fully-allocated words (all ones) are skipped
     * in bulk and the lowest clear bit of the first
     * non-full word is taken, so the frame returned
     * is exactly the lowest free frame - the same
     * frame the old bit-by-bit scan from frame 0
     * returned for any bitmap state. Bits beyond
     * total_frames are set at init and never
     * cleared (pmm_free_page refuses them), so no
     * out-of-range frame can be handed out. */
    for (uint32_t w = 0; w < MAX_FRAMES / 32; ++w)
    {
        uint32_t word = bitmap[w];
        if (word == 0xFFFFFFFFu)
            continue;
        for (uint32_t b = 0; b < 32; ++b)
        {
            if (!(word & (1u << b)))
            {
                uint32_t f = w * 32 + b;
                bitmap_set(f);
                return (uint64_t)f * PAGE_SIZE;
            }
        }
    }
    return 0; /* out of memory */
}

void pmm_free_page(uint64_t addr)
{
    uint32_t frame = (uint32_t)(addr / PAGE_SIZE);
    if (frame < total_frames)
        bitmap_clear(frame);
}

/* Phase 20 inc.3: free frames = clear bits over
 * [0, total_frames). A pure read of the bitmap: no
 * allocation state changes, safe to call from any
 * context the diagnostic syscalls run in. */
uint32_t pmm_free_count(void)
{
    uint32_t n = 0;
    for (uint32_t f = 0; f < total_frames; ++f)
        if (!bitmap_test(f))
            ++n;
    return n;
}

uint32_t pmm_total_frames(void)
{
    return total_frames;
}
