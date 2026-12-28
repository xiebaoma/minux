#ifndef MINUX_X86_64_PAGING_H
#define MINUX_X86_64_PAGING_H

#include <stdint.h>
#include <minux/page.h>

/* High-half 64 TiB linear direct map covering physical RAM (PML4 slots 256..383). */
#define X86_DIRECT_MAP_BASE UINT64_C(0xffff800000000000)
#define X86_DIRECT_MAP_SIZE (UINT64_C(1) << 46)

#define X86_PML4_SHIFT 39
/* Each user root owns the canonical low half, with page zero reserved. */
#define X86_USER_BASE PAGE_SIZE
#define X86_USER_LIMIT (UINT64_C(1) << 47)

/* 2 MiB PD-level large page granularity used by direct-map and I/O mappings. */
#define X86_LARGE_PAGE_SHIFT 21
#define X86_LARGE_PAGE_SIZE (UINT64_C(1) << X86_LARGE_PAGE_SHIFT)

struct x86_boot_info;
struct x86_page_table;
struct arch_pgd;

/*
 * Read-only fork prototype for x86 selftests. Like arch_pgd_fork(), but both
 * roots may only read existing mappings and destroy the entire address space.
 */
bool x86_pgd_fork_shared(struct arch_pgd *dst, struct arch_pgd *src);

/*
 * Build the kernel 4-level page tables (high-half direct map plus temporary
 * low-half identity aliases) and activate them in CR3, or return an early boot
 * diagnostic string on failure.
 */
const char *x86_paging_init(const struct x86_boot_info *info);
_Noreturn void x86_enter_high_half(uint64_t info_pa, uint64_t stack_top_pa,
                                  uint64_t loader_cr3, uintptr_t offset);
/*
 * Called once executing in the high half (after reloading GDT/IDT) to tear
 * down the temporary low-half identity aliases and flush the TLB.
 */
void x86_paging_finish(void);

uint64_t x86_physical_limit(void);
/*
 * Pin a supervisor-only, NX PDPT at an unused high-half PML4 slot before any
 * user roots are created so all user PGDs inherit and share the subtree.
 */
struct x86_page_table *x86_alloc_kernel_data_pdpt(uintptr_t base);
/*
 * Map a single 2 MiB or 4 KiB leaf inside @pdpt.
 * Returns the mapped size in bytes, or 0 on failure.
 */
size_t x86_map_kernel_data_leaf(struct x86_page_table *pdpt, uintptr_t va, uint64_t pa,
                                size_t size, bool writable, unsigned int pat_index);
/*
 * Unmap whole leaves in [@start, @end) and reclaim empty descendant tables.
 * The root @pdpt itself remains permanently pinned.
 */
void x86_unmap_kernel_range(struct x86_page_table *pdpt, uintptr_t start, uintptr_t end);

static inline uint64_t x86_read_cr3(void)
{
    uint64_t value;

    __asm__ volatile("mov %%cr3, %0" : "=r"(value));
    return value;
}

#endif
