#ifndef _ASM_X86_64_PAGE_H
#define _ASM_X86_64_PAGE_H

#include <minux/types.h>

#define PAGE_SHIFT 12
#define PAGE_SIZE  (1UL << PAGE_SHIFT)

/* Address conversion within the direct-map window installed by x86_paging_init(). */
void *arch_phys_to_virt(u64 phys);
bool arch_virt_to_phys(const void *addr, u64 *phys);

#endif /* _ASM_X86_64_PAGE_H */
