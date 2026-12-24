#include <minux/buddy.h>
#include <minux/bug.h>
#include <minux/limits.h>
#include <minux/memblock.h>
#include <minux/page.h>
#include <minux/spinlock.h>
#include "page_internal.h"

/*
 * Index entry mapping one contiguous physical RAM region [start_pfn, end_pfn)
 * to its tightly packed slice inside page_map. Physical holes between RAM
 * regions consume no descriptor memory and act as coalescing boundaries.
 */
struct page_bank {
	u64 start_pfn;
	u64 end_pfn;
	struct page *pages;
};

struct free_area {
	struct list_head blocks;
	u64 nr_blocks;
};

static struct page *page_map;
static u64 page_map_bytes;
static u64 managed_pages;
static struct page_bank banks[MEMBLOCK_MAX_REGIONS];
static unsigned int nr_banks;
/*
 * Protects all mutable buddy state (free_areas, block counts, and per-page
 * state/order/refs) after buddy_init(). Lock ordering with slab is
 * slab_lock -> buddy_lock. Read-only boot fields (page_map, banks,
 * managed_pages, page->pfn) require no lock.
 */
static struct spinlock buddy_lock = SPINLOCK_INIT;
static struct free_area free_areas[BUDDY_MAX_ORDER + 1];

static const struct page_bank *find_bank(u64 pfn)
{
	for (unsigned int i = 0; i < nr_banks; i++) {
		if (pfn >= banks[i].start_pfn && pfn < banks[i].end_pfn)
			return &banks[i];
	}
	return NULL;
}

/*
 * Link an independent free block head onto free_areas[order]. Every entry on
 * the freelist is the head of its own 2^order block (PAGE_FREE_HEAD), while
 * the remaining 2^order - 1 pages of the block stay PAGE_BLOCK_TAIL.
 */
static void add_free_block(struct page *page, unsigned int order)
{
	struct free_area *area = &free_areas[order];

	page->state = PAGE_FREE_HEAD;
	page->order = order;
	list_add(&page->buddy_link, &area->blocks);
	area->nr_blocks++;
}

/*
 * Detach a free block head from its freelist while holding buddy_lock.
 * Resetting state to PAGE_BLOCK_TAIL prepares the higher-PFN half to become
 * an interior page upon coalescing; alloc_pages() overwrites it for the
 * allocated head.
 */
static void remove_free_block(struct page *page)
{
	list_del(&page->buddy_link);
	free_areas[page->order].nr_blocks--;
	page->state = PAGE_BLOCK_TAIL;
}

/*
 * Memblock visitor that populates free_areas[] from one usable PFN range
 * [start, end) (i.e. memory - reserved). Greedily splits the range into the
 * largest blocks that both fit and are naturally aligned by absolute PFN so
 * buddy XOR pairing works during future coalescing.
 */
static bool seed_range(u64 start, u64 end, void *data)
{
	const struct page_bank *bank = find_bank(start);
	struct page *pages = bank->pages;

	(void)data;
	managed_pages += end - start;
	/* Mark usable pages as tails; block heads are promoted below. */
	for (u64 pfn = start; pfn < end; pfn++)
		pages[pfn - bank->start_pfn].state = PAGE_BLOCK_TAIL;

	while (start < end) {
		unsigned int order = BUDDY_MAX_ORDER;
		u64 nr_pages = 1ULL << order;

		/* Pick the largest naturally PFN-aligned block that fits. */
		while (nr_pages > end - start || (start & (nr_pages - 1))) {
			order--;
			nr_pages >>= 1;
		}
		add_free_block(&pages[start - bank->start_pfn], order);
		start += nr_pages;
	}
	return true;
}

bool buddy_init(struct memblock *map)
{
	u64 nr_pages = memblock_memory_pages(map);
	u64 bytes, phys;
	struct page *next;

	if (page_map || !nr_pages || nr_pages > SIZE_MAX / sizeof(*page_map))
		return false;
	bytes = nr_pages * sizeof(*page_map);
	/*
	 * Reserve the page_map array itself in @map before scanning free
	 * ranges so its backing pages remain PAGE_RESERVED. All complete RAM
	 * pages (including reserved ones) receive descriptors to keep bank
	 * indexing O(1) and allow virt_to_page() on reserved RAM.
	 */
	if (!memblock_alloc_pages(map, pfn_up(bytes), &phys))
		return false;
	page_map = arch_phys_to_virt(phys);
	page_map_bytes = bytes;
	next = page_map;

	for (unsigned int i = 0; i < map->memory.count; i++) {
		u64 start = pfn_up(map->memory.regions[i].start);
		u64 end = map->memory.regions[i].end / PAGE_SIZE;

		if (start >= end)
			continue;
		banks[nr_banks++] = (struct page_bank){ start, end, next };
		for (u64 pfn = start; pfn < end; pfn++)
			*next++ = (struct page){ .pfn = pfn, .state = PAGE_RESERVED };
	}
	for (unsigned int order = 0; order <= BUDDY_MAX_ORDER; order++)
		INIT_LIST_HEAD(&free_areas[order].blocks);
	memblock_for_each_free_range(map, seed_range, NULL);
	return true;
}

struct page *alloc_pages(unsigned int order)
{
	unsigned int current = order;
	struct page *page = NULL;
	unsigned long flags;

	if (!page_map || order > BUDDY_MAX_ORDER)
		return NULL;
	flags = spin_lock_irqsave(&buddy_lock);
	while (current <= BUDDY_MAX_ORDER && list_empty(&free_areas[current].blocks))
		current++;
	if (current > BUDDY_MAX_ORDER)
		goto out_unlock;

	page = list_first_entry(&free_areas[current].blocks, struct page, buddy_link);
	remove_free_block(page);
	/*
	 * Split down to the requested order: keep the lower-PFN half for
	 * further splitting and return each upper-PFN half to the next lower
	 * freelist. Pointer arithmetic is valid because a block never crosses
	 * a page_bank boundary.
	 */
	while (current > order) {
		current--;
		add_free_block(page + (1ULL << current), current);
	}
	page->state = PAGE_ALLOCATED_HEAD;
	page->order = order;
	page->owner = PAGE_OWNER_BUDDY;
	page->refs = 1;

out_unlock:
	spin_unlock_irqrestore(&buddy_lock, flags);
	return page;
}

static bool release_pages(struct page *page, unsigned int order, bool put_ref)
{
	uintptr_t base = (uintptr_t)page_map;
	uintptr_t addr = (uintptr_t)page;
	const struct page_bank *bank;
	unsigned long flags;
	bool freed = false;

	/*
	 * Validate descriptor bounds and alignment before dereferencing @page.
	 * Any failed check leaves allocator state unchanged.
	 */
	if (order > BUDDY_MAX_ORDER || addr < base || addr - base >= page_map_bytes ||
	    (addr - base) % sizeof(*page))
		return false;
	flags = spin_lock_irqsave(&buddy_lock);
	if (page->state != PAGE_ALLOCATED_HEAD || page->order != order ||
	    (put_ref && page->owner != PAGE_OWNER_BUDDY))
		goto out_unlock;
	/*
	 * Shared pages (refs > 1) are only released via put_page(); a direct
	 * free_pages() call is rejected to prevent premature reclamation.
	 */
	if (page->refs > 1) {
		if (put_ref) {
			page->refs--;
			freed = true;
		}
		goto out_unlock;
	}
	bank = find_bank(page->pfn);
	page->state = PAGE_BLOCK_TAIL;

	while (order < BUDDY_MAX_ORDER) {
		u64 buddy_pfn = page->pfn ^ (1ULL << order);
		struct page *buddy;

		/*
		 * Flip bit @order of the absolute PFN to locate the buddy
		 * sharing the same (order + 1) parent block. Never coalesce
		 * across bank boundaries or into non-free/mismatched blocks.
		 */
		if (buddy_pfn < bank->start_pfn || buddy_pfn >= bank->end_pfn)
			break;
		buddy = &bank->pages[buddy_pfn - bank->start_pfn];
		if (buddy->state != PAGE_FREE_HEAD || buddy->order != order)
			break;
		remove_free_block(buddy);
		if (buddy_pfn < page->pfn)
			page = buddy;
		order++;
	}
	add_free_block(page, order);
	freed = true;

out_unlock:
	spin_unlock_irqrestore(&buddy_lock, flags);
	return freed;
}

bool free_pages(struct page *page, unsigned int order)
{
	return release_pages(page, order, false);
}

bool get_page(struct page *page)
{
	unsigned long flags = spin_lock_irqsave(&buddy_lock);
	bool ok = page->state == PAGE_ALLOCATED_HEAD && page->order == 0 &&
		  page->owner == PAGE_OWNER_BUDDY && page->refs < UINT_MAX;

	if (ok)
		page->refs++;
	spin_unlock_irqrestore(&buddy_lock, flags);
	return ok;
}

/* Drop one reference on a shared order-0 page, freeing it when refs hits 0. */
void put_page(struct page *page)
{
	BUG_ON(!release_pages(page, 0, true));
}

unsigned int page_ref_count(const struct page *page)
{
	unsigned long flags = spin_lock_irqsave(&buddy_lock);
	unsigned int refs = page->refs;

	spin_unlock_irqrestore(&buddy_lock, flags);
	return refs;
}

u64 page_to_phys(const struct page *page)
{
	return page->pfn * PAGE_SIZE;
}

void *page_address(const struct page *page)
{
	return arch_phys_to_virt(page_to_phys(page));
}

struct page *virt_to_page(const void *addr)
{
	const struct page_bank *bank;
	u64 phys, pfn;

	if (!arch_virt_to_phys(addr, &phys))
		return NULL;
	pfn = phys / PAGE_SIZE;
	bank = find_bank(pfn);
	return bank ? &bank->pages[pfn - bank->start_pfn] : NULL;
}

u64 buddy_managed_pages(void)
{
	return managed_pages;
}

/* Hold buddy_lock so summing across all orders sees a consistent snapshot. */
u64 buddy_free_pages(void)
{
	u64 pages = 0;
	unsigned long flags = spin_lock_irqsave(&buddy_lock);

	for (unsigned int order = 0; order <= BUDDY_MAX_ORDER; order++)
		pages += free_areas[order].nr_blocks << order;
	spin_unlock_irqrestore(&buddy_lock, flags);
	return pages;
}

/* Hold buddy_lock for a data-race-free count outside splits/coalescing. */
u64 buddy_free_blocks(unsigned int order)
{
	unsigned long flags;
	u64 blocks;

	if (order > BUDDY_MAX_ORDER)
		return 0;
	flags = spin_lock_irqsave(&buddy_lock);
	blocks = free_areas[order].nr_blocks;
	spin_unlock_irqrestore(&buddy_lock, flags);
	return blocks;
}
