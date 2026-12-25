#include <minux/page.h>
#include <minux/paging.h>
#include <minux/printk.h>
#include "boot.h"
#include "cpu.h"
#include "ioremap.h"
#include "paging.h"

/* A single shared PML4 entry immediately above the direct map. */
#define X86_IOMAP_BASE (X86_DIRECT_MAP_BASE + X86_DIRECT_MAP_SIZE)
#define X86_IOMAP_SIZE (UINT64_C(1) << X86_PML4_SHIFT)
#define CPUID_PAT (1U << 16)
#define MSR_PAT 0x277U
#define PAT_UC 0U

static const struct x86_boot_info *boot_info;
static struct x86_page_table *io_pdpt;
static unsigned int uc_index;

const char *x86_ioremap_init(const struct x86_boot_info *info)
{
    uint32_t features;
    x86_cpuid(1, &features);
    if (!(features & CPUID_PAT))
        return "CPU does not support PAT";
    uint64_t pat = x86_read_msr(MSR_PAT);
    for (uc_index = 0; uc_index < 8; uc_index++) {
        if ((uint8_t)(pat >> (uc_index * 8)) == PAT_UC)
            break;
    }
    if (uc_index == 8)
        return "active PAT has no UC entry";

    io_pdpt = x86_alloc_kernel_data_pdpt(X86_IOMAP_BASE);
    if (!io_pdpt)
        return "cannot allocate I/O window page table";
    boot_info = info;
    ioremap_init(X86_IOMAP_BASE, X86_IOMAP_SIZE, X86_LARGE_PAGE_SIZE, x86_physical_limit());
    return NULL;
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

bool arch_ioremap_pages(uintptr_t va, u64 pa, size_t size, enum ioremap_type type)
{
    uintptr_t start = va;
    bool writable = type == IOREMAP_MMIO;
    unsigned int pat_index = writable ? uc_index : 0;

    while (size) {
        size_t step = x86_map_kernel_data_leaf(io_pdpt, va, pa, size, writable, pat_index);

        if (!step) {
            x86_unmap_kernel_range(io_pdpt, start, va);
            return false;
        }
        va += step;
        pa += step;
        size -= step;
    }
    return true;
}

void arch_iounmap_pages(uintptr_t va, size_t size)
{
    x86_unmap_kernel_range(io_pdpt, va, va + size);
}

const void *x86_map_acpi(u64 phys, size_t size)
{
    return ioremap_range(phys, size, IOREMAP_FIRMWARE);
}
