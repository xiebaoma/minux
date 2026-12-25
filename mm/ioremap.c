#include <minux/ioremap.h>
#include <minux/page.h>
#include <minux/paging.h>
#include <minux/slab.h>
#include <minux/spinlock.h>

/*
 * Record of one occupied virtual range [page_base(addr), end) inside the
 * shared kernel I/O window. Nodes are linked in ascending virtual-address
 * order; gaps between adjacent nodes (and the window bounds) are free holes.
 *
 * @addr preserves the caller's sub-page offset so iounmap() can match the
 * exact returned pointer while page_base(addr) recovers the page-aligned
 * mapping start. Physical addresses are tracked solely in the page tables.
 */
struct io_mapping {
	uintptr_t addr;
	uintptr_t end;
	struct io_mapping *next;
};

static struct io_mapping *mappings;
/*
 * Protects @mappings and concurrent I/O page-table updates.
 * Lock ordering is mapping_lock -> buddy_lock; metadata allocation and
 * freeing happen outside this lock to avoid nesting slab_lock.
 */
static struct spinlock mapping_lock;
/*
 * Shared high-half I/O window parameters initialized once during boot.
 * Before ioremap_init(), physical_limit is 0 so all mapping requests fail.
 */
static uintptr_t window_base, window_end;
static size_t window_large_page_size;
static u64 physical_limit;

/*
 * Register the shared kernel I/O virtual window [@base, @base + @size),
 * its power-of-two @large_page_size, and the architectural @phys_limit.
 * The window is backed by a pinned high-half root page-table subtree shared
 * across all user PGDs.
 */
void ioremap_init(uintptr_t base, size_t size, size_t large_page_size, u64 phys_limit)
{
	window_base = base;
	window_end = base + size;
	window_large_page_size = large_page_size;
	physical_limit = phys_limit;
}

/* Round @addr down to its containing PAGE_SIZE boundary. */
static uintptr_t page_base(uintptr_t addr)
{
	return addr & ~(PAGE_SIZE - 1);
}

/*
 * Map physical range [@phys, @phys + @size) into the shared I/O window with
 * attributes selected by @type, returning a pointer that preserves the
 * caller's page offset. Rolls back cleanly and returns NULL on failure.
 */
void *ioremap_range(u64 phys, size_t size, enum ioremap_type type)
{
	/* Reject empty ranges, page zero, and ranges past physical_limit. */
	if (!size || phys < PAGE_SIZE || phys >= physical_limit || size > physical_limit - phys)
		return NULL;
	u64 start = page_base(phys);
	u64 end = pfn_up(phys + size) * PAGE_SIZE;
	size_t span = end - start;

	/* Validate the whole page-aligned span so RAM cannot be aliased. */
	if (span > window_end - window_base || !arch_ioremap_range_allowed(start, end, type))
		return NULL;

	/* Allocate metadata outside mapping_lock to avoid nesting slab_lock. */
	struct io_mapping *area = kmalloc(sizeof(*area));
	if (!area)
		return NULL;
	unsigned long flags = spin_lock_irqsave(&mapping_lock);
	uintptr_t va = window_base;
	struct io_mapping **link = &mappings;

	/* First-fit scan over free gaps [va, limit) in the sorted list. */
	for (;; link = &(*link)->next) {
		uintptr_t limit = *link ? page_base((*link)->addr) : window_end;

		if (span <= limit - va) {
			/*
			 * Match VA and PA offsets within a large page when
			 * the gap has room, so unaligned ranges still hit
			 * large-page boundaries together in the interior.
			 */
			size_t padding = (start - va) & (window_large_page_size - 1);

			if (span >= window_large_page_size && padding <= limit - va - span)
				va += padding;
			break;
		}
		if (!*link)
			goto fail;
		va = (*link)->end;
	}
	if (!arch_ioremap_pages(va, start, span, type))
		goto fail;

	/* Record the offset-preserving handle and splice it into @mappings. */
	area->addr = va + (phys - start);
	area->end = va + span;
	area->next = *link;
	*link = area;
	spin_unlock_irqrestore(&mapping_lock, flags);
	return (void *)(va + (phys - start));

fail:
	spin_unlock_irqrestore(&mapping_lock, flags);
	kfree(area);
	return NULL;
}

volatile void *ioremap(u64 phys, size_t size)
{
	return ioremap_range(phys, size, IOREMAP_MMIO);
}

void iounmap(const volatile void *addr)
{
	if (!addr)
		return;
	unsigned long flags = spin_lock_irqsave(&mapping_lock);
	struct io_mapping **link = &mappings;

	/* Match the exact caller pointer, including its page offset. */
	while (*link && (*link)->addr != (uintptr_t)addr)
		link = &(*link)->next;
	struct io_mapping *area = *link;
	if (area) {
		uintptr_t va = page_base(area->addr);

		arch_iounmap_pages(va, area->end - va);
		*link = area->next;
	}
	spin_unlock_irqrestore(&mapping_lock, flags);
	/* Free metadata outside mapping_lock to avoid nesting slab_lock. */
	kfree(area);
}
