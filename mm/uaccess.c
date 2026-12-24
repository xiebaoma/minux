#include <minux/buddy.h>
#include <minux/errno.h>
#include <minux/mm.h>
#include <minux/page.h>
#include <minux/paging.h>
#include <minux/string.h>
#include <minux/task.h>
#include <minux/uaccess.h>

/*
 * Copy between kernel memory and the current task's user address space.
 *
 * Walk and validate each page in software rather than dereferencing user
 * pointers directly, copying through the kernel's linear direct mapping.
 * Returns the number of bytes that could not be copied (0 on full success).
 */
static size_t copy_user(void *to, const void *from, size_t size, bool to_user)
{
	struct mm_struct *mm = task_current()->mm;
	uintptr_t addr = (uintptr_t)(to_user ? to : from);
	uintptr_t base = arch_user_base();
	uintptr_t limit = arch_user_limit();
	unsigned int access = to_user ? VM_WRITE : VM_READ;

	/* Check [addr, addr + size) with subtraction to avoid wraparound. */
	if (!size || !mm || addr < base || addr >= limit || size > limit - addr)
		return size;

	while (size) {
		size_t offset = addr & (PAGE_SIZE - 1);
		size_t chunk = PAGE_SIZE - offset;
		struct page *page = mm_user_page(mm, addr, access);
		char *mapped;

		if (!page)
			break;
		if (chunk > size)
			chunk = size;
		/* Access the validated page only via the kernel linear mapping. */
		mapped = (char *)page_address(page) + offset;
		if (to_user) {
			memcpy(mapped, from, chunk);
			from = (const char *)from + chunk;
		} else {
			memcpy(to, mapped, chunk);
			to = (char *)to + chunk;
		}
		addr += chunk;
		size -= chunk;
	}
	return size;
}

size_t copy_from_user(void *to, uintptr_t from, size_t size)
{
	size_t remaining = copy_user(to, (const void *)from, size, false);

	/* Zero the uncopied tail to avoid leaking uninitialized kernel memory. */
	if (remaining)
		memset((char *)to + (size - remaining), 0, remaining);
	return remaining;
}

size_t copy_to_user(uintptr_t to, const void *from, size_t size)
{
	return copy_user((void *)to, from, size, true);
}

/*
 * Copy @size bytes to user space with all-or-nothing semantics.
 *
 * Pre-fault and resolve COW on every destination page before writing so
 * that a fault on a later page leaves the user buffer untouched. Returns
 * 0 on success or -EFAULT on failure.
 */
int copy_to_user_exact(uintptr_t to, const void *from, size_t size)
{
	struct mm_struct *mm = task_current()->mm;
	uintptr_t base = arch_user_base();
	uintptr_t limit = arch_user_limit();

	if (!size)
		return 0;
	if (!mm || to < base || to >= limit || size > limit - to)
		return -EFAULT;
	/*
	 * The current task owns @mm exclusively, so once every target page is
	 * faulted in and COW-resolved here, mappings remain valid during copy.
	 */
	for (uintptr_t addr = to; addr < to + size; addr = (addr & ~(PAGE_SIZE - 1)) + PAGE_SIZE)
		if (!mm_user_page(mm, addr, VM_WRITE))
			return -EFAULT;
	return copy_to_user(to, from, size) ? -EFAULT : 0;
}

/*
 * Copy a NUL-terminated string from user space, stopping at the first NUL
 * byte so unmapped pages past the end of the string are never touched.
 * Returns the length including NUL, -EFAULT on bad address, or -E2BIG if
 * no NUL is found within @limit bytes.
 */
long copy_string_from_user(char *to, uintptr_t from, size_t limit)
{
	struct mm_struct *mm = task_current()->mm;
	size_t copied = 0;

	if (!mm)
		return -EFAULT;
	while (copied < limit) {
		size_t offset = from % PAGE_SIZE;
		size_t count = PAGE_SIZE - offset;
		struct page *page = mm_user_page(mm, from, VM_READ);
		const char *src;

		if (!page)
			return -EFAULT;
		src = (const char *)page_address(page) + offset;
		if (count > limit - copied)
			count = limit - copied;
		for (size_t i = 0; i < count; i++) {
			to[copied++] = src[i];
			if (!src[i])
				return copied;
		}
		from += count;
	}
	return -E2BIG;
}
