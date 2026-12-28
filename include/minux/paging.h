#ifndef _MINUX_PAGING_H
#define _MINUX_PAGING_H

#include <minux/types.h>

struct arch_pgd;
struct page;

enum ioremap_type {
	IOREMAP_MMIO,
	IOREMAP_FIRMWARE,
};

/*
 * Register the shared kernel I/O virtual window before creating user roots.
 * Architecture firmware mappings share the same window and iounmap().
 */
void ioremap_init(uintptr_t base, size_t size, size_t large_page_size, u64 phys_limit);
void *ioremap_range(u64 phys, size_t size, enum ioremap_type type);
bool arch_ioremap_range_allowed(u64 start, u64 end, enum ioremap_type type);
/*
 * Map/unmap a page-aligned I/O range. Mapping rolls back the entire range on
 * failure; unmapping reclaims only empty page-table pages, never I/O frames.
 */
bool arch_ioremap_pages(uintptr_t va, u64 pa, size_t size, enum ioremap_type type);
void arch_iounmap_pages(uintptr_t va, size_t size);

/* Inclusive lower bound and exclusive upper bound of user virtual addresses. */
uintptr_t arch_user_base(void);
uintptr_t arch_user_limit(void);

/* Allocate a new user root page table sharing the kernel high-half mappings. */
struct arch_pgd *arch_pgd_alloc(void);
/*
 * Switch to @pgd with local interrupts disabled and synchronize translations.
 * Passing NULL activates the kernel-only root page table.
 */
void arch_pgd_activate(struct arch_pgd *pgd);
/*
 * Map an order-0 user data page at @va and synchronize translations.
 * Takes ownership of @page on success; leaves the table unchanged on failure.
 */
bool arch_pgd_map(struct arch_pgd *pgd, uintptr_t va, struct page *page,
		  unsigned int vm_flags);
/*
 * Unmap the page-aligned user range [@start, @end), drop data-page references,
 * reclaim empty descendant page tables, and flush translations if active.
 * On allocation failure, return false with all mappings intact.
 */
bool arch_pgd_unmap_range(struct arch_pgd *pgd, uintptr_t start, uintptr_t end);
/*
 * Clone user mappings from @src into an empty root @dst with COW protection.
 * On failure the caller destroys @dst while @src remains unmodified.
 */
bool arch_pgd_fork(struct arch_pgd *dst, struct arch_pgd *src);
/*
 * Replace a COW leaf at @va with the caller-prepared private @page, restore
 * write permission, and flush translations. Return false if the PT could
 * not be made private. Data page references are managed by the caller.
 */
bool arch_pgd_resolve_cow(struct arch_pgd *pgd, uintptr_t va, struct page *page);
#define PGD_COW (1U << 4)
/*
 * Borrow the user page mapped at @va. When non-NULL, *@access receives the
 * effective VM_READ/WRITE/EXEC permissions and PGD_COW flag.
 */
struct page *arch_pgd_user_page(const struct arch_pgd *pgd, uintptr_t va,
				unsigned int *access);
/* Free an inactive user root along with its private page tables and data pages. */
void arch_pgd_free(struct arch_pgd *pgd);

#endif /* _MINUX_PAGING_H */
