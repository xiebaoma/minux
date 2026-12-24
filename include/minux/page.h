#ifndef _MINUX_PAGE_H
#define _MINUX_PAGE_H

#include <minux/types.h>

/*
 * Architecture code provides PAGE_SIZE and the direct linear RAM mapping.
 * The mapping must preserve page offsets and physical contiguity, be active
 * before buddy_init(), and remain valid for the lifetime of the allocator.
 *
 * Once established, arch_virt_to_phys() translates purely against the linear
 * window bounds: it returns false outside the window and true inside it even
 * without checking page tables. Validating RAM ranges is up to buddy.
 */
#include <asm/page.h>

/*
 * Convert a byte address or length to a PFN / page count rounded up
 * (ceil(address / PAGE_SIZE)). Divide first so values near ULLONG_MAX
 * cannot overflow.
 */
static inline u64 pfn_up(u64 address)
{
	return address / PAGE_SIZE + (address % PAGE_SIZE != 0);
}

#endif /* _MINUX_PAGE_H */
