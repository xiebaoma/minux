#include <minux/ioremap.h>
#include <minux/page.h>
#include <minux/printk.h>
#include <minux/slab.h>
#include <minux/spinlock.h>
#include "boot.h"
#include "cpu.h"
#include "ioremap.h"
#include "paging.h"

#define CPUID_PAT (1U << 16)
#define MSR_PAT 0x277U
#define PAT_UC 0U

/* Ordered by virtual address. The caller owns the pointer including its page offset. */
struct io_mapping {
    uintptr_t addr;
    uintptr_t end;
    struct io_mapping *next;
};

static struct io_mapping *mappings;
static struct spinlock mapping_lock;
static const struct x86_boot_info *boot_info;
static uint64_t physical_limit;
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
    physical_limit = x86_init_io_paging();
    boot_info = info;
    return physical_limit ? NULL : "cannot allocate I/O window page table";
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

static uintptr_t page_base(uintptr_t addr)
{
    return addr & ~(PAGE_SIZE - 1);
}

static void *map_physical(uint64_t phys, size_t size, bool mmio)
{
    if (!size || phys < PAGE_SIZE || phys >= physical_limit || size > physical_limit - phys)
        return NULL;
    uint64_t start = page_base(phys);
    uint64_t end = pfn_up(phys + size) * PAGE_SIZE;
    size_t span = end - start;
    if (span > X86_IOMAP_SIZE)
        return NULL;
    if (!(mmio ? mmio_range_allowed(start, end) : acpi_range_allowed(start, end)))
        return NULL;

    struct io_mapping *area = kmalloc(sizeof(*area));
    if (!area)
        return NULL;
    unsigned long flags = spin_lock_irqsave(&mapping_lock);
    uintptr_t va = X86_IOMAP_BASE;
    struct io_mapping **link = &mappings;

    for (;; link = &(*link)->next) {
        uintptr_t limit = *link ? page_base((*link)->addr) : X86_IOMAP_BASE + X86_IOMAP_SIZE;
        if (span <= limit - va) {
            /* Prefer large leaves when the necessary padding also fits. */
            size_t padding = (start - va) & (X86_LARGE_PAGE_SIZE - 1);
            if (span >= X86_LARGE_PAGE_SIZE && padding <= limit - va - span)
                va += padding;
            break;
        }
        if (!*link)
            goto fail;
        va = (*link)->end;
    }
    if (!x86_map_io_pages(va, start, span, mmio ? uc_index : 0, mmio))
        goto fail;
    area->addr = va + (phys - start);
    area->end = va + span;
    area->next = *link;
    *link = area;
    spin_unlock_irqrestore(&mapping_lock, flags);
    return (void *)(va + (phys - start));

fail:
    spin_unlock_irqrestore(&mapping_lock, flags);
    kfree(area);
    return NULL;
}

volatile void *ioremap(u64 phys, size_t size)
{
    return map_physical(phys, size, true);
}

void iounmap(const volatile void *addr)
{
    if (!addr)
        return;
    unsigned long flags = spin_lock_irqsave(&mapping_lock);
    struct io_mapping **link = &mappings;

    while (*link && (*link)->addr != (uintptr_t)addr)
        link = &(*link)->next;
    struct io_mapping *area = *link;
    if (area) {
        uintptr_t va = page_base(area->addr);
        x86_unmap_io_pages(va, area->end - va);
        *link = area->next;
    }
    spin_unlock_irqrestore(&mapping_lock, flags);
    kfree(area);
}

const void *x86_map_acpi(u64 phys, size_t size)
{
    return map_physical(phys, size, false);
}
