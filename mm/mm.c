#include <minux/buddy.h>
#include <minux/errno.h>
#include <minux/mm.h>
#include <minux/page.h>
#include <minux/paging.h>
#include <minux/slab.h>
#include <minux/string.h>
#include <minux/task.h>

struct mm_struct *mm_alloc(void)
{
	struct mm_struct *mm = kzalloc(sizeof(*mm));

	if (!mm)
		return NULL;
	/*
	 * Allocates only the root page table (empty user half, shared kernel
	 * high half); user subtables are populated lazily on map or fork.
	 */
	mm->pgd = arch_pgd_alloc();
	if (!mm->pgd) {
		kfree(mm);
		return NULL;
	}
	mm->mmap_limit = arch_user_limit();
	INIT_LIST_HEAD(&mm->vmas);
	return mm;
}

void mm_destroy(struct mm_struct *mm)
{
	struct vm_area_struct *vma, *next;

	if (!mm)
		return;
	/*
	 * Recursively tears down user subtables, drops data page references,
	 * and frees the root table without touching shared kernel mappings.
	 */
	arch_pgd_free(mm->pgd);
	list_for_each_entry_safe(vma, next, &mm->vmas, vm_link) {
		list_del(&vma->vm_link);
		kfree(vma);
	}
	kfree(mm);
}

/* Insert a new VMA immediately before @pos (or at tail if @pos == &mm->vmas). */
static struct vm_area_struct *insert_vma(struct mm_struct *mm, struct list_head *pos,
					uintptr_t start, uintptr_t end, unsigned int flags)
{
	struct vm_area_struct *vma = kmalloc(sizeof(*vma));

	if (!vma)
		return NULL;
	vma->vm_start = start;
	vma->vm_end = end;
	vma->vm_flags = flags;
	vma->vm_mm = mm;
	list_add_tail(&vma->vm_link, pos);
	return vma;
}

struct mm_struct *mm_dup(struct mm_struct *src)
{
	struct mm_struct *dst = mm_alloc();
	const struct vm_area_struct *vma;

	if (!dst)
		return NULL;
	dst->mmap_limit = src->mmap_limit;
	list_for_each_entry(vma, &src->vmas, vm_link) {
		/* Source list is already address-sorted; append directly. */
		if (!insert_vma(dst, &dst->vmas, vma->vm_start, vma->vm_end, vma->vm_flags))
			goto fail;
	}
	/*
	 * Clone user subtables into the empty dst->pgd, share data pages via
	 * refcounts, and write-protect both sides for COW. On failure, @src
	 * remains unmodified and mm_destroy() reclaims any partial clone.
	 */
	if (!arch_pgd_fork(dst->pgd, src->pgd))
		goto fail;
	return dst;
fail:
	mm_destroy(dst);
	return NULL;
}

/*
 * Check that [start, end) does not overlap any existing VMA and return the
 * successor node before which to insert (or &mm->vmas for tail insertion).
 * Returns NULL if [start, end) overlaps an existing VMA.
 */
static struct list_head *find_free_slot(struct mm_struct *mm, uintptr_t start,
					uintptr_t end)
{
	struct list_head *pos;

	list_for_each(pos, &mm->vmas) {
		struct vm_area_struct *vma =
			list_entry(pos, struct vm_area_struct, vm_link);

		if (end <= vma->vm_start)
			return pos;
		if (start < vma->vm_end)
			return NULL;
	}
	return &mm->vmas;
}

const struct vm_area_struct *mm_add_vma(struct mm_struct *mm, uintptr_t start,
				       uintptr_t end, unsigned int flags)
{
	struct list_head *pos;

	if (start < arch_user_base() || start >= end || end > arch_user_limit() ||
	    (start | end) % PAGE_SIZE || !(flags & VM_ACCESS_MASK) ||
	    (flags & ~(VM_ACCESS_MASK | VM_ANON)) ||
	    ((flags & VM_WRITE) && !(flags & VM_READ)))
		return NULL;
	pos = find_free_slot(mm, start, end);
	return pos ? insert_vma(mm, pos, start, end, flags) : NULL;
}

uintptr_t mm_mmap_anon(struct mm_struct *mm, uintptr_t hint, size_t len,
		       unsigned int vm_flags, int *err)
{
	struct list_head *pos, *cur;
	const uintptr_t base = arch_user_base();
	uintptr_t limit, ceiling, start;

	if (!mm || !len || !(vm_flags & VM_ACCESS_MASK) ||
	    (vm_flags & ~(VM_ACCESS_MASK | VM_ANON)) ||
	    ((vm_flags & VM_WRITE) && !(vm_flags & VM_READ))) {
		if (err)
			*err = -EINVAL;
		return 0;
	}
	limit = mm->mmap_limit;
	if (limit > arch_user_limit())
		limit = arch_user_limit();
	limit &= ~(uintptr_t)(PAGE_SIZE - 1);
	/*
	 * Both @limit and @base are page-aligned, so checking len <= limit - base
	 * also guarantees that rounding @len up to a page boundary cannot overflow.
	 */
	if (limit <= base || len > limit - base) {
		if (err)
			*err = -ENOMEM;
		return 0;
	}
	len = pfn_up(len) * PAGE_SIZE;
	vm_flags |= VM_ANON;

	/* Honor an advisory @hint when aligned and free; otherwise fall back. */
	if (hint >= base && !(hint % PAGE_SIZE) && hint <= limit - len) {
		pos = find_free_slot(mm, hint, hint + len);
		if (pos) {
			start = hint;
			goto insert;
		}
	}

	/*
	 * Top-down search over the sorted VMA list. @ceiling tracks the upper
	 * bound of the current candidate gap and @pos is the successor node to
	 * insert before.
	 */
	ceiling = limit;
	pos = &mm->vmas;
	for (cur = mm->vmas.prev; cur != &mm->vmas; cur = cur->prev) {
		struct vm_area_struct *vma =
			list_entry(cur, struct vm_area_struct, vm_link);

		if (vma->vm_start >= ceiling) {
			pos = cur;
			continue;
		}
		if (vma->vm_end < ceiling && ceiling - vma->vm_end >= len) {
			start = ceiling - len;
			goto insert;
		}
		if (vma->vm_start <= base) {
			ceiling = base;
			break;
		}
		ceiling = vma->vm_start;
		pos = cur;
	}
	if (ceiling <= base || ceiling - base < len) {
		if (err)
			*err = -ENOMEM;
		return 0;
	}
	start = ceiling - len;

insert:
	/* Only register the VMA; backing pages are demand-allocated on fault. */
	if (!insert_vma(mm, pos, start, start + len, vm_flags)) {
		if (err)
			*err = -ENOMEM;
		return 0;
	}
	if (err)
		*err = 0;
	return start;
}

int mm_munmap(struct mm_struct *mm, uintptr_t start, size_t len)
{
	const uintptr_t limit = arch_user_limit();
	struct vm_area_struct *vma, *next;
	uintptr_t end;
	struct vm_area_struct *right = NULL;

	/*
	 * @start may lie below arch_user_base() (e.g. 0); unmapping unmapped
	 * holes is a valid no-op as long as @start is page-aligned and in range.
	 */
	if (!mm || !len || start % PAGE_SIZE || start >= limit ||
	    len > limit - start)
		return -EINVAL;
	end = start + pfn_up(len) * PAGE_SIZE;

	const struct vm_area_struct *first = find_vma(mm, start);
	if (!first || first->vm_start >= end)
		return 0;
	if (first->vm_start < start && end < first->vm_end) {
		right = kmalloc(sizeof(*right));
		if (!right)
			return -ENOMEM;
		*right = *first;
		right->vm_start = end;
	}
	/* Commit the VMA edits only after all fallible page-table work succeeds. */
	if (!arch_pgd_unmap_range(mm->pgd, start, end)) {
		kfree(right);
		return -ENOMEM;
	}

	list_for_each_entry_safe(vma, next, &mm->vmas, vm_link) {
		if (vma->vm_end <= start)
			continue;
		if (vma->vm_start >= end)
			break;
		if (right) {
			vma->vm_end = start;
			list_add(&right->vm_link, &vma->vm_link);
			break;
		}
		if (start <= vma->vm_start && vma->vm_end <= end) {
			list_del(&vma->vm_link);
			kfree(vma);
		} else if (vma->vm_start < start) {
			vma->vm_end = start;
		} else {
			vma->vm_start = end;
			break;
		}
	}
	return 0;
}

const struct vm_area_struct *find_vma(const struct mm_struct *mm, uintptr_t addr)
{
	const struct vm_area_struct *vma;

	list_for_each_entry(vma, &mm->vmas, vm_link) {
		if (addr < vma->vm_end)
			return vma;
	}
	return NULL;
}

/*
 * Allocate a zeroed page via the kernel's high-half linear direct mapping,
 * then install the corresponding user PTE in the low half.
 */
static struct page *populate_vma_page(const struct vm_area_struct *vma, uintptr_t addr)
{
	struct page *page = alloc_pages(0);

	if (!page)
		return NULL;
	memset(page_address(page), 0, PAGE_SIZE);
	if (!arch_pgd_map(vma->vm_mm->pgd, addr, page, vma->vm_flags & VM_ACCESS_MASK)) {
		free_pages(page, 0);
		return NULL;
	}
	return page;
}

struct page *mm_populate_page(struct mm_struct *mm, uintptr_t addr)
{
	const struct vm_area_struct *vma;

	if (addr % PAGE_SIZE)
		return NULL;
	/* Validate @addr against an existing VMA and inherit its access flags. */
	vma = find_vma(mm, addr);
	if (!vma || addr < vma->vm_start)
		return NULL;
	return populate_vma_page(vma, addr);
}

/*
 * Break COW on a write to @addr. If @old is still shared, copy it into a new
 * frame; otherwise reuse @old in place. The architecture makes the leaf
 * private before installing the page.
 */
static struct page *resolve_cow(struct mm_struct *mm, uintptr_t addr, struct page *old)
{
	struct page *page = old;

	if (page_ref_count(old) > 1) {
		page = alloc_pages(0);
		if (!page)
			return NULL;
		memcpy(page_address(page), page_address(old), PAGE_SIZE);
	}
	if (!arch_pgd_resolve_cow(mm->pgd, addr, page)) {
		if (page != old)
			put_page(page);
		return NULL;
	}
	if (page != old)
		put_page(old);
	return page;
}

/*
 * Resolve @addr to a backing page usable with @access, performing COW or
 * anonymous demand-zero allocation when permitted.
 *
 * Shared by hardware fault handling (@fault == true) and active kernel access
 * (@fault == false, e.g. copy_from_user()).
 */
static struct page *resolve_user_page(struct mm_struct *mm, uintptr_t addr,
				      unsigned int access, bool fault)
{
	const struct vm_area_struct *vma = find_vma(mm, addr);
	unsigned int mapped_access;
	struct page *page;

	if (!vma || addr < vma->vm_start || !access || (access & ~VM_ACCESS_MASK) ||
	    (vma->vm_flags & access) != access)
		return NULL;
	page = arch_pgd_user_page(mm->pgd, addr, &mapped_access);
	if (page && (access & VM_WRITE) && (mapped_access & PGD_COW) &&
	    ((mapped_access | VM_WRITE) & access) == access) {
		page = resolve_cow(mm, addr, page);
		if (page)
			task_account_fault(mm, false);
		return page;
	}
	if (page) {
		/*
		 * For a hardware fault, reaching an already-mapped non-COW page
		 * means no PTE update was made; fail instead of retrying in an
		 * infinite fault loop.
		 */
		return !fault && (mapped_access & access) == access ? page : NULL;
	}
	if (!(vma->vm_flags & VM_ANON))
		return NULL;
	page = populate_vma_page(vma, addr & ~(PAGE_SIZE - 1));
	if (page)
		task_account_fault(mm, false);
	return page;
}

bool mm_handle_user_fault(struct mm_struct *mm, uintptr_t addr, unsigned int access)
{
	return resolve_user_page(mm, addr, access, true) != NULL;
}

struct page *mm_user_page(struct mm_struct *mm, uintptr_t addr, unsigned int access)
{
	return resolve_user_page(mm, addr, access, false);
}
