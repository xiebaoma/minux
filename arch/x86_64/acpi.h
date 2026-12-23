#ifndef MINUX_X86_64_ACPI_H
#define MINUX_X86_64_ACPI_H

#include <minux/types.h>
#include <stdint.h>

struct x86_boot_info;
struct hw_info;

/* 
 * ACPI = Advanced Configuration and Power Interface 
 * like FDT/DTB in riscv    
 */

struct x86_acpi_platform {
    uint64_t lapic_base;
    uint64_t hpet_base;
    volatile uint32_t *lapic;
    volatile uint64_t *hpet;
    volatile void *com1_ioapic;
    uint32_t apic_id;
    uint32_t hpet_period_fs;
    uint32_t com1_gsi, com1_pin, com1_irq_flags;
    bool legacy_pic;
    /* Firmware describes no active DMA translation. */
    bool direct_dma;
};

/* Discover the boot CPU's interrupt controllers, HPET, COM1 route and PCIe ECAM windows. */
const char *x86_acpi_init(const struct x86_boot_info *info, struct x86_acpi_platform *platform,
                          struct hw_info *hw);

#endif
