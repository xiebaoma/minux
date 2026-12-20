#include <minux/hwinfo.h>
#include <minux/page.h>
#include <minux/pci.h>
#include <minux/printk.h>
#include <minux/stddef.h>
#include <minux/string.h>
#include "acpi.h"
#include "boot.h"
#include "cpu.h"
#include "hpet.h"
#include "ioapic.h"
#include "paging.h"
#include "serial.h"

#define ACPI_SYSTEM_MEMORY 0
#define MADT_PCAT_COMPAT 1U
#define MADT_IOAPIC 1
#define MADT_INTERRUPT_OVERRIDE 2
#define MADT_LAPIC_ADDRESS_OVERRIDE 5

#define CPUID_APIC (1U << 9)
#define MSR_APIC_BASE 0x1bU
#define APIC_BASE_X2APIC (UINT64_C(1) << 10)
#define APIC_BASE_ENABLED (UINT64_C(1) << 11)
#define APIC_BASE_ADDRESS UINT64_C(0x000ffffffffff000)
#define LAPIC_ID 0x20

#define HPET_REGISTER_SPACE 1024
#define HPET_MAX_PERIOD_FS 100000000U

struct acpi_rsdp {
    char signature[8];
    uint8_t checksum;
    char oem_id[6];
    uint8_t revision;
    uint32_t rsdt_address;
    uint32_t length;
    uint64_t xsdt_address;
    uint8_t extended_checksum;
    uint8_t reserved[3];
} __attribute__((packed));

struct acpi_header {
    char signature[4];
    uint32_t length;
    uint8_t revision;
    uint8_t checksum;
    char oem_id[6];
    char oem_table_id[8];
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
} __attribute__((packed));

struct acpi_madt {
    struct acpi_header header;
    uint32_t lapic_address;
    uint32_t flags;
} __attribute__((packed));

struct acpi_hpet {
    struct acpi_header header;
    uint32_t timer_block_id;
    uint8_t address_space;
    uint8_t bit_width;
    uint8_t bit_offset;
    uint8_t access_size;
    uint64_t address;
    uint8_t number;
    uint16_t minimum_tick;
    uint8_t page_protection;
} __attribute__((packed));

struct acpi_mcfg_allocation {
    uint64_t address;
    uint16_t segment;
    uint8_t bus_start, bus_end;
    uint32_t reserved;
} __attribute__((packed));

struct acpi_mcfg {
    struct acpi_header header;
    uint64_t reserved;
    struct acpi_mcfg_allocation allocations[];
} __attribute__((packed));

_Static_assert(offsetof(struct acpi_rsdp, length) == X86_BOOT_RSDP_SIZE, "ACPI 1.0 RSDP size");
_Static_assert(sizeof(struct acpi_rsdp) == 36, "ACPI 2.0 RSDP size");
_Static_assert(sizeof(struct acpi_header) == 36, "ACPI table header size");
_Static_assert(sizeof(struct acpi_madt) == 44, "MADT fixed header size");
_Static_assert(sizeof(struct acpi_hpet) == 56, "HPET table size");
_Static_assert(sizeof(struct acpi_mcfg) == 44, "MCFG fixed header size");
_Static_assert(sizeof(struct acpi_mcfg_allocation) == 16, "MCFG allocation size");

static bool checksum_ok(const void *table, size_t size)
{
    const uint8_t *bytes = table;
    uint8_t sum = 0;

    for (size_t i = 0; i < size; i++)
        sum += bytes[i];
    return sum == 0;
}

static uint64_t acpi_region_end(const struct x86_boot_info *info, uint64_t address)
{
    const uint8_t *memory_map = arch_phys_to_virt(info->memory_map.base);

    for (uint64_t offset = 0; offset < info->memory_map_size; offset += info->descriptor_size) {
        const struct x86_efi_memory_descriptor *entry = x86_efi_descriptor(memory_map, offset);

        if (entry->type != X86_EFI_ACPI_RECLAIM_MEMORY && entry->type != X86_EFI_ACPI_MEMORY_NVS)
            continue;
        uint64_t end = entry->physical_start + entry->pages * PAGE_SIZE;

        if (address >= entry->physical_start && address < end)
            return end;
    }
    return 0;
}

static const void *map_acpi_bytes(const struct x86_boot_info *info, uint64_t address, size_t size)
{
    if (!address || size > UINT64_MAX - address)
        return NULL;

    for (uint64_t cursor = address; cursor < address + size;) {
        cursor = acpi_region_end(info, cursor);
        if (!cursor)
            return NULL;
    }
    return x86_map_boot_firmware(address, size);
}

static const struct acpi_rsdp *map_rsdp(const struct x86_boot_info *info)
{
    const struct acpi_rsdp *rsdp = map_acpi_bytes(info, info->rsdp, X86_BOOT_RSDP_SIZE);

    if (!rsdp || memcmp(rsdp->signature, "RSD PTR ", 8) || !checksum_ok(rsdp, X86_BOOT_RSDP_SIZE))
        return NULL;
    if (rsdp->revision < 2)
        return rsdp;

    rsdp = map_acpi_bytes(info, info->rsdp, sizeof(*rsdp));
    if (!rsdp || rsdp->length < sizeof(*rsdp))
        return NULL;

    size_t length = rsdp->length;
    rsdp = map_acpi_bytes(info, info->rsdp, length);
    return rsdp && checksum_ok(rsdp, length) ? rsdp : NULL;
}

static const struct acpi_header *map_sdt(const struct x86_boot_info *info, uint64_t address,
                                        size_t length)
{
    if (length < sizeof(struct acpi_header))
        return NULL;
    const struct acpi_header *table = map_acpi_bytes(info, address, length);

    return table && checksum_ok(table, length) ? table : NULL;
}

static size_t mcfg_allocation_count(size_t length)
{
    const size_t entry_size = sizeof(struct acpi_mcfg_allocation);

    if (length < sizeof(struct acpi_mcfg) || (length - sizeof(struct acpi_mcfg)) % entry_size)
        return 0;
    size_t count = (length - sizeof(struct acpi_mcfg)) / entry_size;

    return count <= HW_MAX_PCI_HOSTS ? count : 0;
}

static const char *find_tables(const struct x86_boot_info *info, const struct acpi_header **madt,
                               const struct acpi_header **hpet, const struct acpi_header **mcfg,
                               struct hw_info *hw)
{
    const struct acpi_rsdp *rsdp = map_rsdp(info);

    if (!rsdp)
        return "invalid RSDP";

    size_t rsdp_size = rsdp->revision >= 2 ? rsdp->length : X86_BOOT_RSDP_SIZE;

    hw->firmware_blob = (struct hw_mem_range){info->rsdp, info->rsdp + rsdp_size};

    bool use_xsdt = rsdp->revision >= 2 && rsdp->xsdt_address;
    uint64_t address = use_xsdt ? rsdp->xsdt_address : rsdp->rsdt_address;
    size_t entry_size = use_xsdt ? sizeof(uint64_t) : sizeof(uint32_t);
    const struct acpi_header *root = map_acpi_bytes(info, address, sizeof(*root));

    if (!root || memcmp(root->signature, use_xsdt ? "XSDT" : "RSDT", 4))
        return "invalid ACPI root table signature or address";
    root = map_sdt(info, address, root->length);
    if (!root || (root->length - sizeof(*root)) % entry_size)
        return "invalid ACPI root table length or checksum";

    /* The root table's OEM table ID is the available ACPI platform identifier. */
    size_t model_len = sizeof(root->oem_table_id);

    while (model_len && root->oem_table_id[model_len - 1] == ' ')
        model_len--;
    hwinfo_set_model(hw, root->oem_table_id, model_len);

    bool mcfg_seen = false;

    for (size_t offset = sizeof(*root); offset < root->length; offset += entry_size) {
        uint64_t table_address = 0;

        memcpy(&table_address, (const uint8_t *)root + offset, entry_size);
        if (!table_address)
            continue;
        const struct acpi_header *header = map_acpi_bytes(info, table_address, sizeof(*header));

        if (!header) {
            pr_warn("Minux: cannot read ACPI table at 0x%llx\n", (unsigned long long)table_address);
            continue;
        }
        if (!*madt && memcmp(header->signature, "APIC", 4) == 0) {
            *madt = map_sdt(info, table_address, header->length);
            if (!*madt || (*madt)->length < sizeof(struct acpi_madt))
                return "invalid MADT length or checksum";
        } else if (!*hpet && memcmp(header->signature, "HPET", 4) == 0) {
            *hpet = map_sdt(info, table_address, header->length);
            if (!*hpet || (*hpet)->length < sizeof(struct acpi_hpet))
                return "invalid HPET table length or checksum";
        } else if (memcmp(header->signature, "MCFG", 4) == 0) {
            if (mcfg_seen) {
                *mcfg = NULL;
                pr_warn("Minux: duplicate ACPI MCFG table\n");
            } else {
                mcfg_seen = true;
                if (mcfg_allocation_count(header->length))
                    *mcfg = map_sdt(info, table_address, header->length);
                if (!*mcfg)
                    pr_warn("Minux: invalid or unsupported MCFG length or checksum\n");
            }
        }
    }
    if (!mcfg_seen)
        pr_info("Minux: ACPI MCFG table missing\n");
    if (!*madt)
        return "MADT missing";
    return *hpet ? NULL : "HPET table missing";
}

static bool parse_mcfg(const struct acpi_header *header, struct hw_info *hw)
{
    const struct acpi_mcfg *mcfg = (const void *)header;
    const unsigned int initial_count = hw->nr_pci_hosts;
    size_t count = mcfg_allocation_count(header->length);

    if (!count || count > HW_MAX_PCI_HOSTS - initial_count)
        return false;
    for (size_t i = 0; i < count; i++) {
        const struct acpi_mcfg_allocation *allocation = &mcfg->allocations[i];
        /* MCFG addresses are relative to bus zero. hwinfo describes the allocated window. */
        uint64_t offset = (uint64_t)allocation->bus_start * PCI_ECAM_BUS_SIZE;

        if (allocation->bus_start > allocation->bus_end || allocation->address > UINT64_MAX - offset)
            goto invalid;
        struct hw_pci_host host = {
            .access = HW_PCI_ACCESS_ECAM,
            .segment = allocation->segment,
            .bus_start = allocation->bus_start,
            .bus_end = allocation->bus_end,
            .ecam_base = allocation->address + offset,
            .ecam_size = (allocation->bus_end - allocation->bus_start + 1) * PCI_ECAM_BUS_SIZE,
        };

        if (!hwinfo_add_pci_host(hw, &host))
            goto invalid;
    }
    return true;

invalid:
    /* Do not publish a partial MCFG when an allocation is invalid. */
    memset(&hw->pci_hosts[initial_count], 0,
           (hw->nr_pci_hosts - initial_count) * sizeof(hw->pci_hosts[0]));
    hw->nr_pci_hosts = initial_count;
    return false;
}

static bool madt_routes(const struct acpi_madt *madt, struct x86_acpi_platform *platform)
{
    bool lapic_override = false, com1_override = false;

    platform->lapic_base = madt->lapic_address;
    /* ISA interrupts default to identity GSI, active high and edge triggered. */
    platform->com1_gsi = X86_COM1_IRQ;
    platform->com1_irq_flags = HW_IRQ_FLAG_EDGE;

    for (size_t offset = sizeof(*madt); offset < madt->header.length;) {
        const uint8_t *record = (const uint8_t *)madt + offset;

        if (madt->header.length - offset < 2 || record[1] < 2 || record[1] > madt->header.length - offset)
            return false;
        if (record[0] == MADT_LAPIC_ADDRESS_OVERRIDE) {
            if (lapic_override || record[1] != 12)
                return false;
            memcpy(&platform->lapic_base, record + 4, sizeof(platform->lapic_base));
            lapic_override = true;
        } else if (record[0] == MADT_IOAPIC) {
            if (record[1] != 12)
                return false;
        } else if (record[0] == MADT_INTERRUPT_OVERRIDE) {
            if (record[1] != 10)
                return false;
            if (record[2] == 0 && record[3] == X86_COM1_IRQ) {
                uint16_t flags;

                if (com1_override)
                    return false;
                memcpy(&platform->com1_gsi, record + 4, sizeof(platform->com1_gsi));
                memcpy(&flags, record + 8, sizeof(flags));
                unsigned int polarity = flags & 3;
                unsigned int trigger = (flags >> 2) & 3;

                if ((flags & ~0xfU) || polarity == 2 || trigger == 2)
                    return false;
                platform->com1_irq_flags = trigger == 3 ? HW_IRQ_FLAG_LEVEL : HW_IRQ_FLAG_EDGE;
                if (polarity == 3)
                    platform->com1_irq_flags |= HW_IRQ_FLAG_ACTIVE_LO;
                com1_override = true;
            }
        }
        offset += record[1];
    }
    return true;
}

static const char *map_ioapics(const struct x86_boot_info *info, const struct acpi_madt *madt,
                                uint64_t hpet_size, struct x86_acpi_platform *platform)
{
    for (size_t offset = sizeof(*madt); offset < madt->header.length;) {
        const uint8_t *record = (const uint8_t *)madt + offset;

        offset += record[1]; /* Lengths were validated by madt_routes(). */
        if (record[0] != MADT_IOAPIC)
            continue;

        uint32_t address, gsi_base;

        memcpy(&address, record + 4, sizeof(address));
        memcpy(&gsi_base, record + 8, sizeof(gsi_base));
        if (!address || address % PAGE_SIZE || address == platform->lapic_base ||
            ((uint64_t)address < platform->hpet_base + hpet_size &&
             platform->hpet_base < (uint64_t)address + PAGE_SIZE))
            return "invalid MADT I/O APIC address";

        volatile void *mmio = x86_map_boot_mmio(info, address, PAGE_SIZE);

        if (!mmio)
            return "cannot map I/O APIC registers as UC";
        unsigned int count = x86_ioapic_mask_all(mmio);

        if (!count)
            return "invalid I/O APIC redirection count";
        if (platform->com1_gsi >= gsi_base && platform->com1_gsi - gsi_base < count) {
            if (platform->com1_ioapic_base)
                return "multiple I/O APICs claim the COM1 GSI";
            platform->com1_ioapic_base = address;
            platform->com1_pin = platform->com1_gsi - gsi_base;
        }
    }
    return platform->com1_ioapic_base ? NULL : "no I/O APIC route for COM1";
}

const char *x86_acpi_init(const struct x86_boot_info *info, struct x86_acpi_platform *platform,
                          struct hw_info *hw)
{
    const struct acpi_header *madt_header = NULL, *hpet_header = NULL, *mcfg_header = NULL;
    const char *error = find_tables(info, &madt_header, &hpet_header, &mcfg_header, hw);

    if (error)
        return error;

    if (mcfg_header) {
        if (parse_mcfg(mcfg_header, hw))
            pr_info("Minux: ACPI MCFG: %u ECAM windows\n", hw->nr_pci_hosts);
        else
            pr_warn("Minux: invalid MCFG allocations\n");
    }

    const struct acpi_madt *madt = (const void *)madt_header;
    const struct acpi_hpet *hpet = (const void *)hpet_header;
    struct x86_acpi_platform discovered = {
        .legacy_pic = (madt->flags & MADT_PCAT_COMPAT) != 0,
        .hpet_base = hpet->address,
    };

    if (!madt_routes(madt, &discovered))
        return "invalid MADT interrupt records";
    uint64_t lapic_base = discovered.lapic_base;
    uint64_t hpet_base = hpet->address;

    if (!lapic_base || lapic_base % PAGE_SIZE)
        return "invalid MADT local APIC address or record";
    if (hpet->address_space != ACPI_SYSTEM_MEMORY || hpet->bit_offset || !hpet_base ||
        hpet_base % sizeof(uint64_t) || hpet_base > UINT64_MAX - HPET_REGISTER_SPACE)
        return "invalid HPET register block address";

    uint32_t features;

    x86_cpuid(1, &features);
    if (!(features & CPUID_APIC))
        return "CPU has no local APIC";
    uint64_t apic_base = x86_read_msr(MSR_APIC_BASE);

    if (!(apic_base & APIC_BASE_ENABLED) || (apic_base & APIC_BASE_X2APIC))
        return "local APIC is not in xAPIC mode";
    if ((apic_base & APIC_BASE_ADDRESS) != lapic_base)
        return "MADT local APIC address differs from IA32_APIC_BASE";
    if (hpet_base < lapic_base + PAGE_SIZE && lapic_base < hpet_base + HPET_REGISTER_SPACE)
        return "HPET register block overlaps the local APIC";

    const volatile uint8_t *lapic_mmio = x86_map_boot_mmio(info, lapic_base, PAGE_SIZE);

    if (!lapic_mmio)
        return "cannot map local APIC registers as UC";

    uint32_t apic_id = *(const volatile uint32_t *)(lapic_mmio + LAPIC_ID) >> 24;

    if (!hwinfo_add_cpu(hw, apic_id, true, true))
        return "cannot record boot CPU APIC ID";

    const volatile uint64_t *hpet_mmio = x86_map_boot_mmio(info, hpet_base, HPET_REGISTER_SPACE);

    if (!hpet_mmio)
        return "cannot map HPET registers as UC";

    uint64_t hpet_caps = *hpet_mmio;
    uint32_t period = hpet_caps >> 32;

    if (!(uint8_t)hpet_caps || !period || period > HPET_MAX_PERIOD_FS)
        return "invalid HPET capabilities";

    uint64_t config_end = HPET_TIMER_CONFIG(x86_hpet_timer_count(hpet_caps) - 1) + sizeof(uint64_t);

    /* Cover all advertised comparator configuration registers. */
    if (config_end > HPET_REGISTER_SPACE) {
        if (hpet_base > UINT64_MAX - config_end ||
            (hpet_base < lapic_base + PAGE_SIZE && lapic_base < hpet_base + config_end) ||
            !x86_map_boot_mmio(info, hpet_base, config_end))
            return "cannot map all HPET comparator registers";
    }

    error = map_ioapics(info, madt, config_end > HPET_REGISTER_SPACE ? config_end : HPET_REGISTER_SPACE,
                        &discovered);
    if (error)
        return error;
    discovered.apic_id = apic_id;
    discovered.hpet_period_fs = period;
    *platform = discovered;
    return NULL;
}
