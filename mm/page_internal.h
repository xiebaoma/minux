#ifndef _MINUX_PAGE_INTERNAL_H
#define _MINUX_PAGE_INTERNAL_H

#include <minux/list.h>

/*
 * Page lifecycle states:
 * - PAGE_RESERVED:       RAM excluded from buddy management; never coalesced.
 * - PAGE_BLOCK_TAIL:     non-head page inside a free or allocated block.
 * - PAGE_FREE_HEAD:      head page of a free block on free_areas[order].
 * - PAGE_ALLOCATED_HEAD: head page of an allocated block held by a caller.
 */
enum page_state {
	PAGE_RESERVED,
	PAGE_BLOCK_TAIL,
	PAGE_FREE_HEAD,
	PAGE_ALLOCATED_HEAD,
};

enum page_owner {
	PAGE_OWNER_BUDDY,	/* Direct alloc_pages() caller */
	PAGE_OWNER_SLAB,	/* Order-0 page backing small slab objects */
	PAGE_OWNER_KMALLOC,	/* Multi-page large kmalloc() allocation */
};

/*
 * Per-page descriptor stored contiguously per RAM bank in page_map.
 * Within a multi-page block, subsequent pages are addressed by pointer
 * arithmetic (page + offset) rather than linked pointers; buddy_link only
 * chains independent free block heads on the same order list.
 */
struct page {
	/*
	 * Free block heads use buddy_link to sit on free_areas[order].blocks;
	 * allocated block heads record ownership and reference count.
	 */
	union {
		struct list_head buddy_link;
		struct {
			enum page_owner owner;
			unsigned int refs;
		};
	};
	u64 pfn;
	enum page_state state;
	unsigned int order;
};

#endif /* _MINUX_PAGE_INTERNAL_H */
