#ifndef MINUX_X86_64_ACPI_H
#define MINUX_X86_64_ACPI_H

#include <minux/types.h>
#include <stdint.h>

struct x86_boot_info;
struct hw_info;

struct x86_acpi_platform {
    uint64_t lapic_base;
    uint64_t hpet_base;
    uint32_t apic_id;
    uint32_t hpet_period_fs;
    bool legacy_pic;
};

/* Discover and map the boot CPU's xAPIC and the first HPET block. Record common firmware data. */
const char *x86_acpi_init(const struct x86_boot_info *info, struct x86_acpi_platform *platform,
                          struct hw_info *hw);

#endif
