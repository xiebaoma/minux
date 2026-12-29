#ifndef _MINUX_MM_H
#define _MINUX_MM_H

#include <minux/types.h>

struct arch_pgd;
struct page;

enum vm_flags {
	VM_READ  = 1U << 0,
	VM_WRITE = 1U << 1,
	VM_EXEC  = 1U << 2,
	VM_ANON  = 1U << 3, /* Demand-allocate a zeroed page on fault. */
};

#define VM_ACCESS_MASK (VM_READ | VM_WRITE | VM_EXEC)

/*
 * Per-process user virtual address space.
 * @pgd:        Root page table (empty user half; shares kernel high half).
 * @mmap_limit: Upper bound for anonymous mmap allocations.
 * @vma_root:   AVL tree of non-overlapping VMAs keyed by vm_start.
 */
struct mm_struct {
	struct arch_pgd *pgd;
	uintptr_t mmap_limit;
	struct vm_area_struct *vma_root;
};

/*
 * Contiguous virtual memory area [vm_start, vm_end).
 * Both endpoints are strictly PAGE_SIZE-aligned.
 */
struct vm_area_struct {
	uintptr_t vm_start;
	uintptr_t vm_end;
	unsigned int vm_flags;
	int height;
	struct mm_struct *vm_mm;
	struct vm_area_struct *parent, *left, *right;

	/* Subtree bounds and largest gap strictly between its mappings. */
	uintptr_t min_start, max_end, max_gap;
};

/*
 * Address space lifecycle (requires buddy and slab allocators).
 * VMAs may be added, trimmed, or split on an exclusive mm at runtime;
 * mm_destroy() must only be called on an inactive mm.
 */
struct mm_struct *mm_alloc(void);
struct mm_struct *mm_dup(struct mm_struct *src);
void mm_destroy(struct mm_struct *mm);

/*
 * Register a page-aligned [start, end) VMA. Writable mappings must also be
 * readable. The returned VMA is owned by @mm.
 */
const struct vm_area_struct *mm_add_vma(struct mm_struct *mm, uintptr_t start,
				       uintptr_t end, unsigned int flags);
/*
 * Register an anonymous mapping within [arch_user_base(), mm->mmap_limit).
 * @hint is advisory; returns the mapped start address on success, or 0 with
 * a negative errno stored in *@err on failure.
 */
uintptr_t mm_mmap_anon(struct mm_struct *mm, uintptr_t hint, size_t len,
		       unsigned int vm_flags, int *err);
/*
 * Unmap [start, align_up(start + len)), trimming or splitting overlapping VMAs
 * and tearing down backing page table entries.
 */
int mm_munmap(struct mm_struct *mm, uintptr_t start, size_t len);
/* Return the first VMA satisfying addr < vm_end, or NULL if none exists. */
const struct vm_area_struct *find_vma(const struct mm_struct *mm, uintptr_t addr);
/*
 * Visit every VMA in @mm in ascending address order until @visit returns
 * false or all VMAs have been visited.
 */
void mm_for_each_vma(const struct mm_struct *mm,
		     bool (*visit)(uintptr_t start, uintptr_t end,
				   unsigned int flags, void *arg),
		     void *arg);

/*
 * Eagerly allocate and map a zeroed page at a page-aligned, unmapped address
 * within an existing VMA. Ownership transfers to @mm on success.
 */
struct page *mm_populate_page(struct mm_struct *mm, uintptr_t addr);

/*
 * Resolve a valid anonymous demand-zero fault or COW write fault.
 * Returns true if the faulting instruction may be retried.
 */
bool mm_handle_user_fault(struct mm_struct *mm, uintptr_t addr, unsigned int access);
/*
 * Borrow a user page for kernel access (e.g. copy_from_user()), populating an
 * anonymous page or resolving COW as needed. Ownership remains with @mm.
 */
struct page *mm_user_page(struct mm_struct *mm, uintptr_t addr, unsigned int access);

#endif /* _MINUX_MM_H */
