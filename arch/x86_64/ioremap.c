#include <minux/page.h>
#include <minux/paging.h>
#include <minux/printk.h>
#include "boot.h"
#include "ioremap.h"
#include "paging.h"

static const struct x86_boot_info *boot_info;

const char *x86_ioremap_init(const struct x86_boot_info *info)
{
    boot_info = info;
    return x86_init_io_paging();
}

static bool overlaps_boot_range(uint64_t start, uint64_t end, struct x86_boot_range range)
{
    return start < range.base + range.size && range.base < end;
}

static bool mmio_range_allowed(uint64_t start, uint64_t end)
{
    const uint8_t *map = arch_phys_to_virt(boot_info->memory_map.base);

    /* These three direct mappings are installed independently of the EFI descriptors. */
    if (overlaps_boot_range(start, end, boot_info->kernel) ||
        overlaps_boot_range(start, end, boot_info->bootstrap) ||
        overlaps_boot_range(start, end, boot_info->memory_map))
        return false;

    /* MMIO windows can be absent from the EFI map. Never alias ordinary RAM as UC. */
    for (uint64_t i = 0; i < boot_info->memory_map_size; i += boot_info->descriptor_size) {
        const struct x86_efi_memory_descriptor *d = x86_efi_descriptor(map, i);
        if (d->type == X86_EFI_MEMORY_MAPPED_IO || d->type == X86_EFI_RESERVED_MEMORY)
            continue;
        if (d->physical_start < end && start < d->physical_start + d->pages * PAGE_SIZE) {
            pr_warn("ioremap: [0x%llx, 0x%llx) overlaps EFI memory type %u\n",
                    (u64)start, (u64)end, d->type);
            return false;
        }
    }
    return true;
}

static uint64_t acpi_region_end(uint64_t address)
{
    const uint8_t *memory_map = arch_phys_to_virt(boot_info->memory_map.base);

    for (uint64_t offset = 0; offset < boot_info->memory_map_size; offset += boot_info->descriptor_size) {
        const struct x86_efi_memory_descriptor *entry = x86_efi_descriptor(memory_map, offset);

        if (entry->type != X86_EFI_ACPI_RECLAIM_MEMORY && entry->type != X86_EFI_ACPI_MEMORY_NVS)
            continue;
        uint64_t end = entry->physical_start + entry->pages * PAGE_SIZE;

        if (address >= entry->physical_start && address < end)
            return end;
    }
    return 0;
}

static bool acpi_range_allowed(uint64_t start, uint64_t end)
{
    while (start < end) {
        start = acpi_region_end(start);
        if (!start)
            return false;
    }
    return true;
}

bool arch_ioremap_range_allowed(u64 start, u64 end, enum ioremap_type type)
{
    return type == IOREMAP_MMIO ? mmio_range_allowed(start, end) : acpi_range_allowed(start, end);
}

const void *x86_map_acpi(u64 phys, size_t size)
{
    return ioremap_range(phys, size, IOREMAP_FIRMWARE);
}
