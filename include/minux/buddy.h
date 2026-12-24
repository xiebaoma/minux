#ifndef _MINUX_BUDDY_H
#define _MINUX_BUDDY_H

#include <minux/types.h>

/* Order n represents 2^n contiguous pages; BUDDY_MAX_ORDER is inclusive. */
#define BUDDY_MAX_ORDER 10

struct memblock;
struct page;

/*
 * Initialize the buddy allocator once during boot. Reserves space for the
 * page descriptor array in @map first, then takes over all remaining free
 * RAM ranges (memory - reserved).
 */
bool buddy_init(struct memblock *map);

/*
 * Allocate a naturally aligned block of 2^order contiguous physical pages
 * (also contiguous in the kernel direct linear mapping). Returns the head
 * page descriptor of the block, or NULL on failure.
 */
struct page *alloc_pages(unsigned int order);

/*
 * Free a block previously returned by alloc_pages() with the exact same head
 * @page and @order. Returns false without modifying allocator state if the
 * arguments are invalid or the page is still shared (refs > 1).
 */
bool free_pages(struct page *page, unsigned int order);

/*
 * Reference counting for shared order-0 PAGE_OWNER_BUDDY pages (e.g. COW).
 * A freshly allocated page starts with refs == 1; the final put_page()
 * releases the physical page back to the buddy allocator.
 */
bool get_page(struct page *page);
void put_page(struct page *page);
unsigned int page_ref_count(const struct page *page);
u64 page_to_phys(const struct page *page);

/* Return the virtual address of @page in the kernel direct-map window. */
void *page_address(const struct page *page);

/*
 * Resolve a direct-mapped virtual address (including interior offsets) to its
 * RAM page descriptor, including reserved RAM pages. Returns NULL outside the
 * linear window or in physical address holes.
 */
struct page *virt_to_page(const void *addr);

u64 buddy_managed_pages(void);
u64 buddy_free_pages(void);
u64 buddy_free_blocks(unsigned int order);

#endif /* _MINUX_BUDDY_H */
