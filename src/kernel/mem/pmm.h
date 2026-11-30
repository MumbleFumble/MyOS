#pragma once

#include <stdint.h>
#include "multiboot.h"

void pmm_init(struct memory_map *memmap);
uint64_t pmm_alloc_page(void);
void pmm_free_page(uint64_t addr);
/* Phase 20 inc.3 (P2 observability): read-only counts over
 * the allocation bitmap; neither mutates allocator state. */
uint32_t pmm_free_count(void);
uint32_t pmm_total_frames(void);
