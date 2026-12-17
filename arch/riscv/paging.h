#ifndef _ASM_RISCV_BOOT_PAGING_H
#define _ASM_RISCV_BOOT_PAGING_H

#include <minux/compiler.h>
#include <minux/types.h>

struct memblock;
struct memblock_region;

/* 建立启动页表并切到高半地址，随后进入 start_kernel。 */
void riscv_paging_init(struct memblock *map, const struct memblock_region *mmio,
		       size_t nr_mmio) __noreturn;

#endif /* _ASM_RISCV_BOOT_PAGING_H */
