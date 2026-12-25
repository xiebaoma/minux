#ifndef MINUX_X86_64_PAGING_H
#define MINUX_X86_64_PAGING_H

#include <stdint.h>
#include <minux/page.h>

#define X86_DIRECT_MAP_BASE UINT64_C(0xffff800000000000)
#define X86_DIRECT_MAP_SIZE (UINT64_C(1) << 46)

#define X86_PML4_SHIFT 39
/* Each user root owns the low canonical half, with page zero reserved. */
#define X86_USER_BASE PAGE_SIZE
#define X86_USER_LIMIT (UINT64_C(1) << 47)

#define X86_LARGE_PAGE_SHIFT 21
#define X86_LARGE_PAGE_SIZE (UINT64_C(1) << X86_LARGE_PAGE_SHIFT)

struct x86_boot_info;
struct x86_page_table;

/* Install temporary identity and high mappings, or return an early boot diagnostic. */
const char *x86_paging_init(const struct x86_boot_info *info);
_Noreturn void x86_enter_high_half(uint64_t info_pa, uint64_t stack_top_pa,
                                  uint64_t loader_cr3, uintptr_t offset);
/* Called from the high half after reloading the trap tables. */
void x86_paging_finish(void);

uint64_t x86_physical_limit(void);
/* Pin a supervisor-only, NX subtree at an unused PML4 slot before creating user roots. */
struct x86_page_table *x86_alloc_kernel_data_pdpt(uintptr_t base);
/* Map one leaf in this subtree. Return its size in bytes, or zero on failure. */
size_t x86_map_kernel_data_leaf(struct x86_page_table *pdpt, uintptr_t va, uint64_t pa,
                                size_t size, bool writable, unsigned int pat_index);
/* Remove whole leaves and reclaim empty descendants. The PDPT stays pinned. */
void x86_unmap_kernel_range(struct x86_page_table *pdpt, uintptr_t start, uintptr_t end);

static inline uint64_t x86_read_cr3(void)
{
    uint64_t value;

    __asm__ volatile("mov %%cr3, %0" : "=r"(value));
    return value;
}

#endif
