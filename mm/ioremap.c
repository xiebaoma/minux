#include <minux/ioremap.h>
#include <minux/page.h>
#include <minux/paging.h>
#include <minux/slab.h>
#include <minux/spinlock.h>

/* 按虚拟地址排列，addr 保留调用者请求的页内偏移。 */
struct io_mapping {
	uintptr_t addr;
	uintptr_t end;
	struct io_mapping *next;
};

static struct io_mapping *mappings;
static struct spinlock mapping_lock;
static uintptr_t window_base, window_end;
static size_t window_large_page_size;
static u64 physical_limit;

void ioremap_init(uintptr_t base, size_t size, size_t large_page_size, u64 phys_limit)
{
	window_base = base;
	window_end = base + size;
	window_large_page_size = large_page_size;
	physical_limit = phys_limit;
}

static uintptr_t page_base(uintptr_t addr)
{
	return addr & ~(PAGE_SIZE - 1);
}

void *ioremap_range(u64 phys, size_t size, enum ioremap_type type)
{
	if (!size || phys < PAGE_SIZE || phys >= physical_limit || size > physical_limit - phys)
		return NULL;
	u64 start = page_base(phys);
	u64 end = pfn_up(phys + size) * PAGE_SIZE;
	size_t span = end - start;

	if (span > window_end - window_base || !arch_ioremap_range_allowed(start, end, type))
		return NULL;

	struct io_mapping *area = kmalloc(sizeof(*area));
	if (!area)
		return NULL;
	unsigned long flags = spin_lock_irqsave(&mapping_lock);
	uintptr_t va = window_base;
	struct io_mapping **link = &mappings;

	for (;; link = &(*link)->next) {
		uintptr_t limit = *link ? page_base((*link)->addr) : window_end;

		if (span <= limit - va) {
			/* 空间允许时，让 VA 与 PA 的大页内偏移相同。 */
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

	while (*link && (*link)->addr != (uintptr_t)addr)
		link = &(*link)->next;
	struct io_mapping *area = *link;
	if (area) {
		uintptr_t va = page_base(area->addr);

		arch_iounmap_pages(va, area->end - va);
		*link = area->next;
	}
	spin_unlock_irqrestore(&mapping_lock, flags);
	kfree(area);
}
