#include <minux/buddy.h>
#include <minux/errno.h>
#include <minux/mm.h>
#include <minux/page.h>
#include <minux/paging.h>
#include <minux/slab.h>
#include <minux/string.h>
#include <minux/task.h>

static int vma_height(const struct vm_area_struct *vma)
{
	return vma ? vma->height : 0;
}

static int vma_balance(const struct vm_area_struct *vma)
{
	return vma_height(vma->left) - vma_height(vma->right);
}

/* Only the two gaps adjacent to @vma cross a subtree boundary. */
static void vma_update(struct vm_area_struct *vma)
{
	const struct vm_area_struct *left = vma->left, *right = vma->right;
	int lh = vma_height(left), rh = vma_height(right);
	uintptr_t gap = 0;

	vma->height = 1 + (lh > rh ? lh : rh);
	vma->min_start = left ? left->min_start : vma->vm_start;
	vma->max_end = right ? right->max_end : vma->vm_end;
	if (left) {
		gap = vma->vm_start - left->max_end;
		if (left->max_gap > gap)
			gap = left->max_gap;
	}
	if (right) {
		if (right->min_start - vma->vm_end > gap)
			gap = right->min_start - vma->vm_end;
		if (right->max_gap > gap)
			gap = right->max_gap;
	}
	vma->max_gap = gap;
}

/* Replace the incoming link, leaving the children's links to the caller. */
static void vma_replace(struct vm_area_struct *old, struct vm_area_struct *new)
{
	struct vm_area_struct *parent = old->parent;

	if (!parent)
		old->vm_mm->vma_root = new;
	else if (parent->left == old)
		parent->left = new;
	else
		parent->right = new;
	if (new)
		new->parent = parent;
}

static struct vm_area_struct *vma_rotate_left(struct vm_area_struct *vma)
{
	struct vm_area_struct *pivot = vma->right;

	vma_replace(vma, pivot);
	vma->right = pivot->left;
	if (vma->right)
		vma->right->parent = vma;
	pivot->left = vma;
	vma->parent = pivot;
	vma_update(vma);
	vma_update(pivot);
	return pivot;
}

static struct vm_area_struct *vma_rotate_right(struct vm_area_struct *vma)
{
	struct vm_area_struct *pivot = vma->left;

	vma_replace(vma, pivot);
	vma->left = pivot->right;
	if (vma->left)
		vma->left->parent = vma;
	pivot->right = vma;
	vma->parent = pivot;
	vma_update(vma);
	vma_update(pivot);
	return pivot;
}

/* Bounds and gaps may change even when the height stays the same. */
static void vma_rebalance(struct vm_area_struct *vma)
{
	while (vma) {
		int balance = vma_balance(vma);

		if (balance > 1) {
			if (vma_balance(vma->left) < 0)
				vma_rotate_left(vma->left);
			vma = vma_rotate_right(vma);
		} else if (balance < -1) {
			if (vma_balance(vma->right) > 0)
				vma_rotate_right(vma->right);
			vma = vma_rotate_left(vma);
		} else {
			vma_update(vma);
		}
		vma = vma->parent;
	}
}

static struct vm_area_struct *vma_first(struct vm_area_struct *vma)
{
	while (vma && vma->left)
		vma = vma->left;
	return vma;
}

static struct vm_area_struct *vma_next(struct vm_area_struct *vma)
{
	if (vma->right)
		return vma_first(vma->right);
	while (vma->parent && vma == vma->parent->right)
		vma = vma->parent;
	return vma->parent;
}

/* Return the next mapping so a range unmap can continue across rotations. */
static struct vm_area_struct *vma_remove(struct vm_area_struct *vma)
{
	struct vm_area_struct *parent = vma->parent;
	struct vm_area_struct *next = vma_next(vma);

	if (!vma->left || !vma->right) {
		vma_replace(vma, vma->left ? vma->left : vma->right);
	} else {
		/* Move the successor itself so references to surviving VMAs stay valid. */
		if (next == vma->right) {
			parent = next;
		} else {
			parent = next->parent;
			vma_replace(next, next->right);
			next->right = vma->right;
			next->right->parent = next;
		}
		vma_replace(vma, next);
		next->left = vma->left;
		next->left->parent = next;
	}
	kfree(vma);
	vma_rebalance(parent);
	return next;
}

/* Locate a vacant child link for [start, end), rejecting overlaps. */
static bool vma_find_parent(struct mm_struct *mm, uintptr_t start, uintptr_t end,
			    struct vm_area_struct **parent)
{
	struct vm_area_struct *vma = mm->vma_root;

	*parent = NULL;
	while (vma) {
		*parent = vma;
		if (end <= vma->vm_start)
			vma = vma->left;
		else if (start >= vma->vm_end)
			vma = vma->right;
		else
			return false;
	}
	return true;
}

static struct vm_area_struct *vma_alloc(struct mm_struct *mm, uintptr_t start,
					uintptr_t end, unsigned int flags)
{
	struct vm_area_struct *vma = kmalloc(sizeof(*vma));

	if (vma)
		*vma = (struct vm_area_struct){
			.vm_mm = mm, .vm_start = start, .vm_end = end, .vm_flags = flags,
		};
	return vma;
}

static void vma_link(struct vm_area_struct *parent, struct vm_area_struct *vma)
{
	vma->parent = parent;
	if (!parent)
		vma->vm_mm->vma_root = vma;
	else if (vma->vm_start < parent->vm_start)
		parent->left = vma;
	else
		parent->right = vma;
	vma_rebalance(vma);
}

static struct vm_area_struct *vma_lookup(const struct mm_struct *mm, uintptr_t addr)
{
	struct vm_area_struct *vma = mm->vma_root, *next = NULL;

	while (vma) {
		if (addr < vma->vm_start) {
			next = vma;
			vma = vma->left;
		} else if (addr >= vma->vm_end) {
			vma = vma->right;
		} else {
			return vma;
		}
	}
	return next;
}

const struct vm_area_struct *find_vma(const struct mm_struct *mm, uintptr_t addr)
{
	return vma_lookup(mm, addr);
}

void mm_for_each_vma(const struct mm_struct *mm,
		     bool (*visit)(uintptr_t start, uintptr_t end,
				   unsigned int flags, void *arg),
		     void *arg)
{
	struct vm_area_struct *vma;

	if (!mm)
		return;
	for (vma = vma_first(mm->vma_root); vma; vma = vma_next(vma)) {
		if (!visit(vma->vm_start, vma->vm_end, vma->vm_flags, arg))
			break;
	}
}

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
	return mm;
}

/* Both teardown and cloning visit each node once, with AVL-bounded depth. */
static void vma_free_tree(struct vm_area_struct *vma)
{
	if (!vma)
		return;
	vma_free_tree(vma->left);
	vma_free_tree(vma->right);
	kfree(vma);
}

void mm_destroy(struct mm_struct *mm)
{
	if (!mm)
		return;
	/*
	 * Recursively tears down user subtables, drops data page references,
	 * and frees the root table without touching shared kernel mappings.
	 */
	arch_pgd_free(mm->pgd);
	vma_free_tree(mm->vma_root);
	kfree(mm);
}

static bool vma_clone_tree(struct mm_struct *mm, struct vm_area_struct **link,
			   struct vm_area_struct *parent, const struct vm_area_struct *src)
{
	struct vm_area_struct *vma;

	if (!src)
		return true;
	vma = kmalloc(sizeof(*vma));
	if (!vma)
		return false;
	/* Preserve shape and metadata, but never expose source links on failure. */
	*vma = *src;
	vma->vm_mm = mm;
	vma->parent = parent;
	vma->left = vma->right = NULL;
	*link = vma;
	return vma_clone_tree(mm, &vma->left, vma, src->left) &&
	       vma_clone_tree(mm, &vma->right, vma, src->right);
}

struct mm_struct *mm_dup(struct mm_struct *src)
{
	struct mm_struct *dst = mm_alloc();

	if (!dst)
		return NULL;
	dst->mmap_limit = src->mmap_limit;
	if (!vma_clone_tree(dst, &dst->vma_root, NULL, src->vma_root))
		goto fail;
	/*
	 * Clone user mappings into the empty dst->pgd with COW protection.
	 * On failure, @src remains unmodified and mm_destroy() reclaims @dst.
	 */
	if (!arch_pgd_fork(dst->pgd, src->pgd))
		goto fail;
	return dst;
fail:
	mm_destroy(dst);
	return NULL;
}

static bool valid_vma_flags(unsigned int flags)
{
	return (flags & VM_ACCESS_MASK) && !(flags & ~(VM_ACCESS_MASK | VM_ANON)) &&
	       (!(flags & VM_WRITE) || (flags & VM_READ));
}

const struct vm_area_struct *mm_add_vma(struct mm_struct *mm, uintptr_t start,
				       uintptr_t end, unsigned int flags)
{
	struct vm_area_struct *parent, *vma;

	if (start < arch_user_base() || start >= end || end > arch_user_limit() ||
	    (start | end) % PAGE_SIZE || !valid_vma_flags(flags) ||
	    !vma_find_parent(mm, start, end, &parent))
		return NULL;
	vma = vma_alloc(mm, start, end, flags);
	if (vma)
		vma_link(parent, vma);
	return vma;
}

/*
 * Highest fit in [low, high). All nodes start at or above low, but high
 * may cut through the tree (e.g. the stack is above mmap_limit). Only the
 * path to that cutoff needs partial-subtree checks. For a complete subtree
 * max_gap excludes both outer gaps, so check the upper one first and the
 * lower one only if no internal gap fits.
 */
static uintptr_t vma_find_gap(const struct vm_area_struct *vma, uintptr_t low,
			      uintptr_t high, size_t len)
{
	if (high - low < len)
		return 0;
	if (!vma || vma->min_start >= high)
		return high - len;
	if (vma->max_end <= high) {
		if (high - vma->max_end >= len)
			return high - len;
		if (vma->max_gap < len)
			return vma->min_start - low >= len ? vma->min_start - len : 0;
	}

	if (vma->vm_end < high) {
		uintptr_t addr = vma_find_gap(vma->right, vma->vm_end, high, len);

		if (addr)
			return addr;
	}
	if (vma->vm_start < high)
		high = vma->vm_start;
	return vma_find_gap(vma->left, low, high, len);
}

uintptr_t mm_mmap_anon(struct mm_struct *mm, uintptr_t hint, size_t len,
		       unsigned int vm_flags, int *err)
{
	const uintptr_t base = arch_user_base();
	struct vm_area_struct *parent, *vma;
	uintptr_t limit, start;

	if (!mm || !len || !valid_vma_flags(vm_flags)) {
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
	if (limit <= base || len > limit - base)
		goto no_space;
	len = pfn_up(len) * PAGE_SIZE;

	/* Honor an advisory @hint when aligned and free; otherwise fall back. */
	if (hint >= base && !(hint % PAGE_SIZE) && hint <= limit - len &&
	    vma_find_parent(mm, hint, hint + len, &parent)) {
		start = hint;
	} else {
		start = vma_find_gap(mm->vma_root, base, limit, len);
		if (!start || !vma_find_parent(mm, start, start + len, &parent))
			goto no_space;
	}

	/* Only register the VMA; backing pages are demand-allocated on fault. */
	vma = vma_alloc(mm, start, start + len, vm_flags | VM_ANON);
	if (!vma)
		goto no_space;
	vma_link(parent, vma);
	if (err)
		*err = 0;
	return start;

no_space:
	if (err)
		*err = -ENOMEM;
	return 0;
}

int mm_munmap(struct mm_struct *mm, uintptr_t start, size_t len)
{
	const uintptr_t limit = arch_user_limit();
	struct vm_area_struct *vma, *right = NULL;
	uintptr_t end;

	/*
	 * @start may lie below arch_user_base() (e.g. 0); unmapping unmapped
	 * holes is a valid no-op as long as @start is page-aligned and in range.
	 */
	if (!mm || !len || start % PAGE_SIZE || start >= limit ||
	    len > limit - start)
		return -EINVAL;
	end = start + pfn_up(len) * PAGE_SIZE;

	vma = vma_lookup(mm, start);
	if (!vma || vma->vm_start >= end)
		return 0;
	if (vma->vm_start < start && end < vma->vm_end) {
		right = vma_alloc(mm, end, vma->vm_end, vma->vm_flags);
		if (!right)
			return -ENOMEM;
	}
	/* Commit the VMA edits only after all fallible page-table work succeeds. */
	if (!arch_pgd_unmap_range(mm->pgd, start, end)) {
		kfree(right);
		return -ENOMEM;
	}

	if (right) {
		/* The new immediate successor's path also updates the left half. */
		vma->vm_end = start;
		vma_link(vma->right ? vma_first(vma->right) : vma, right);
		return 0;
	}

	/* Only the two boundary mappings can need trimming, which preserves order. */
	if (vma->vm_start < start) {
		vma->vm_end = start;
		vma_rebalance(vma);
		vma = vma_next(vma);
	}
	while (vma && vma->vm_end <= end)
		vma = vma_remove(vma);
	if (vma && vma->vm_start < end) {
		vma->vm_start = end;
		vma_rebalance(vma);
	}
	return 0;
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
		page = arch_pgd_resolve_cow(mm->pgd, addr);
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
