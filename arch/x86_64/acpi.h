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

struct x86_acpi_reg {
    bool valid;
    bool is_mmio;
    uint16_t port;
    volatile void *mmio;
    uint64_t phys;
};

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
    /* Power management and reset registers from FADT + DSDT/SSDT _S5. */
    struct x86_acpi_reg reset_reg;
    uint8_t reset_value;
    uint16_t smi_cmd;
    uint8_t acpi_enable;
    struct x86_acpi_reg pm1a_cnt;
    struct x86_acpi_reg pm1b_cnt;
    uint8_t slp_typa;
    uint8_t slp_typb;
    bool has_poweroff;
};

/* Discover the boot CPU's interrupt controllers, HPET, COM1 route, PCIe ECAM and FADT power/reset. */
const char *x86_acpi_init(const struct x86_boot_info *info, struct x86_acpi_platform *platform,
                          struct hw_info *hw);
bool x86_aml_find_s5(const uint8_t *aml, size_t size, uint8_t *typa, uint8_t *typb);
int x86_acpi_prepare_power_off(const struct x86_acpi_platform *platform);
void x86_acpi_power_off(const struct x86_acpi_platform *platform);
void x86_acpi_restart(const struct x86_acpi_platform *platform);

#endif
