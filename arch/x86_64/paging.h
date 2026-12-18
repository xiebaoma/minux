#ifndef MINUX_X86_64_PAGING_H
#define MINUX_X86_64_PAGING_H

#include <stdint.h>

#define X86_DIRECT_MAP_BASE UINT64_C(0xffff800000000000)
#define X86_DIRECT_MAP_SIZE (UINT64_C(1) << 46)

#define X86_PML4_SHIFT 39
/* The last PML4 slot in the low canonical half is private to each user root. */
#define X86_USER_LIMIT (UINT64_C(1) << 47)
#define X86_USER_BASE (X86_USER_LIMIT - (UINT64_C(1) << X86_PML4_SHIFT))

struct x86_boot_info;

/* Install temporary identity and high mappings, or return an early boot diagnostic. */
const char *x86_paging_init(const struct x86_boot_info *info);
_Noreturn void x86_enter_high_half(uint64_t info_pa, uint64_t stack_top_pa,
                                  uint64_t loader_cr3, uintptr_t offset);
/* Called from the high half after reloading the trap tables. */
void x86_paging_finish(void);

/* Map firmware and MMIO in the boot tables before creating user roots. */
const void *x86_map_boot_firmware(uint64_t phys, uint64_t size);
volatile void *x86_map_boot_mmio(const struct x86_boot_info *info, uint64_t phys, uint64_t size);

static inline uint64_t x86_read_cr3(void)
{
    uint64_t value;

    __asm__ volatile("mov %%cr3, %0" : "=r"(value));
    return value;
}

#endif
