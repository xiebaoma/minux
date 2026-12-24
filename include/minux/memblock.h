#ifndef _MINUX_MEMBLOCK_H
#define _MINUX_MEMBLOCK_H

#include <minux/types.h>

#define MEMBLOCK_MAX_REGIONS 128

/*
 * Half-open physical byte range [start, end), not required to be page-aligned.
 * Within a memblock_type, entries are kept sorted by address with overlapping
 * or adjacent ranges merged.
 */
struct memblock_region {
	u64 start;
	u64 end;
};

struct memblock_type {
	unsigned int count;
	struct memblock_region regions[MEMBLOCK_MAX_REGIONS];
};

/*
 * Early boot physical memory tracker used before buddy_init() takes over.
 * Free memory is computed on demand as the set difference (memory - reserved).
 */
struct memblock {
	struct memblock_type memory;
	struct memblock_type reserved;
};

extern struct memblock boot_memblock;

/*
 * Record physical RAM or reserved ranges starting from a zero-initialized map.
 * Returns false if the range is empty, overflows u64, or exceeds table capacity.
 */
bool memblock_add(struct memblock *map, u64 start, u64 size);
bool memblock_reserve(struct memblock *map, u64 start, u64 size);

/*
 * First-fit boot allocation of contiguous full pages (skipping physical page 0).
 * Reserves the allocated range before returning its physical base address.
 */
bool memblock_alloc_pages(struct memblock *map, u64 nr_pages, u64 *phys);

/* Return the total number of complete physical RAM pages in map. */
u64 memblock_memory_pages(const struct memblock *map);

/*
 * Iterate free full-page ranges [start_pfn, end_pfn) in ascending address order.
 * @data is an opaque caller context passed through unchanged to @visit.
 * Returning true from @visit continues iteration; returning false stops early.
 */
typedef bool (*memblock_free_visitor)(u64 start_pfn, u64 end_pfn, void *data);
void memblock_for_each_free_range(const struct memblock *map,
				  memblock_free_visitor visit, void *data);

#endif /* _MINUX_MEMBLOCK_H */
