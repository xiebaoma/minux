#include <minux/errno.h>
#include <minux/hwinfo.h>
#include <minux/io.h>
#include <minux/page.h>
#include <minux/ioremap.h>
#include <minux/pci.h>
#include <minux/printk.h>
#include <minux/stddef.h>
#include <minux/string.h>
#include <minux/timer.h>
#include "acpi.h"
#include "boot.h"
#include "cpu.h"
#include "hpet.h"
#include "ioapic.h"
#include "ioremap.h"
#include "serial.h"

#define ACPI_SYSTEM_MEMORY 0
#define ACPI_SYSTEM_IO 1
#define FADT_RESET_REG_SUP (1U << 10)
#define FADT_HW_REDUCED_ACPI (1U << 20)
#define ACPI_PM1_SCI_EN (1U << 0)
#define ACPI_PM1_SLP_TYP_SHIFT 10U
#define ACPI_PM1_SLP_TYP_MASK (7U << ACPI_PM1_SLP_TYP_SHIFT)
#define ACPI_PM1_SLP_EN (1U << 13)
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

#define DMAR_DRHD 0
#define VTD_VERSION 0x00
#define VTD_GSTS 0x1c
#define VTD_GSTS_TES (1U << 31)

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

struct acpi_dmar {
    struct acpi_header header;
    uint8_t host_address_width, flags;
    uint8_t reserved[10];
} __attribute__((packed));

struct acpi_dmar_record {
    uint16_t type, length;
} __attribute__((packed));

struct acpi_dmar_drhd {
    struct acpi_dmar_record record;
    uint8_t flags, reserved;
    uint16_t segment;
    uint64_t address;
} __attribute__((packed));

struct acpi_gas {
    uint8_t address_space;
    uint8_t bit_width;
    uint8_t bit_offset;
    uint8_t access_size;
    uint64_t address;
} __attribute__((packed));

struct acpi_fadt_v1 {
    struct acpi_header header;
    uint32_t firmware_ctrl;
    uint32_t dsdt;
    uint8_t reserved0;
    uint8_t preferred_pm_profile;
    uint16_t sci_int;
    uint32_t smi_cmd;
    uint8_t acpi_enable;
    uint8_t acpi_disable;
    uint8_t s4bios_req;
    uint8_t pstate_cnt;
    uint32_t pm1a_evt_blk;
    uint32_t pm1b_evt_blk;
    uint32_t pm1a_cnt_blk;
    uint32_t pm1b_cnt_blk;
    uint32_t pm2_cnt_blk;
    uint32_t pm_tmr_blk;
    uint32_t gpe0_blk;
    uint32_t gpe1_blk;
    uint8_t pm1_evt_len;
    uint8_t pm1_cnt_len;
    uint8_t pm2_cnt_len;
    uint8_t pm_tmr_len;
    uint8_t gpe0_blk_len;
    uint8_t gpe1_blk_len;
    uint8_t gpe1_base;
    uint8_t cst_cnt;
    uint16_t p_lvl2_lat;
    uint16_t p_lvl3_lat;
    uint16_t flush_size;
    uint16_t flush_stride;
    uint8_t duty_offset;
    uint8_t duty_width;
    uint8_t day_alrm;
    uint8_t mon_alrm;
    uint8_t century;
    uint16_t iapc_boot_arch;
    uint8_t reserved1;
    uint32_t flags;
} __attribute__((packed));

struct acpi_fadt {
    struct acpi_fadt_v1 v1;
    struct acpi_gas reset_reg;
    uint8_t reset_value;
    uint16_t arm_boot_arch;
    uint8_t fadt_minor_version;
    uint64_t x_firmware_ctrl;
    uint64_t x_dsdt;
    struct acpi_gas x_pm1a_evt_blk;
    struct acpi_gas x_pm1b_evt_blk;
    struct acpi_gas x_pm1a_cnt_blk;
    struct acpi_gas x_pm1b_cnt_blk;
} __attribute__((packed));

_Static_assert(offsetof(struct acpi_rsdp, length) == X86_BOOT_RSDP_SIZE, "ACPI 1.0 RSDP size");
_Static_assert(sizeof(struct acpi_rsdp) == 36, "ACPI 2.0 RSDP size");
_Static_assert(sizeof(struct acpi_header) == 36, "ACPI table header size");
_Static_assert(sizeof(struct acpi_madt) == 44, "MADT fixed header size");
_Static_assert(sizeof(struct acpi_hpet) == 56, "HPET table size");
_Static_assert(sizeof(struct acpi_mcfg) == 44, "MCFG fixed header size");
_Static_assert(sizeof(struct acpi_mcfg_allocation) == 16, "MCFG allocation size");
_Static_assert(sizeof(struct acpi_dmar) == 48, "DMAR fixed header size");
_Static_assert(sizeof(struct acpi_dmar_drhd) == 16, "DMAR DRHD fixed header size");
_Static_assert(sizeof(struct acpi_gas) == 12, "ACPI GAS size");
_Static_assert(sizeof(struct acpi_fadt_v1) == 116, "ACPI 1.0 FADT size");
_Static_assert(offsetof(struct acpi_fadt_v1, pm1a_cnt_blk) == 64, "FADT PM1a_CNT offset");
_Static_assert(offsetof(struct acpi_fadt_v1, flags) == 112, "FADT flags offset");
_Static_assert(offsetof(struct acpi_fadt, reset_reg) == 116, "FADT RESET_REG offset");
_Static_assert(offsetof(struct acpi_fadt, reset_value) == 128, "FADT RESET_VALUE offset");
_Static_assert(offsetof(struct acpi_fadt, x_dsdt) == 140, "FADT X_DSDT offset");
_Static_assert(offsetof(struct acpi_fadt, x_pm1a_cnt_blk) == 172, "FADT X_PM1a_CNT offset");
_Static_assert(offsetof(struct acpi_fadt, x_pm1b_cnt_blk) == 184, "FADT X_PM1b_CNT offset");
_Static_assert(sizeof(struct acpi_fadt) == 196, "ACPI FADT parsed prefix size");

static bool checksum_ok(const void *table, size_t size)
{
    const uint8_t *bytes = table;
    uint8_t sum = 0;

    for (size_t i = 0; i < size; i++)
        sum += bytes[i];
    return sum == 0;
}

static bool read_acpi(uint64_t address, void *dst, size_t size)
{
    const void *src = x86_map_acpi(address, size);
    if (!src)
        return false;
    memcpy(dst, src, size);
    iounmap(src);
    return true;
}

static bool read_rsdp(uint64_t address, struct acpi_rsdp *rsdp)
{
    if (!read_acpi(address, rsdp, X86_BOOT_RSDP_SIZE) ||
        memcmp(rsdp->signature, "RSD PTR ", 8) || !checksum_ok(rsdp, X86_BOOT_RSDP_SIZE))
        return false;
    if (rsdp->revision < 2) {
        rsdp->length = X86_BOOT_RSDP_SIZE;
        return true;
    }
    if (!read_acpi(address, rsdp, sizeof(*rsdp)) || rsdp->length < sizeof(*rsdp))
        return false;
    const void *full = x86_map_acpi(address, rsdp->length);
    bool valid = full && checksum_ok(full, rsdp->length);
    iounmap(full);
    return valid;
}

static const struct acpi_header *map_sdt(uint64_t address, size_t length)
{
    if (length < sizeof(struct acpi_header))
        return NULL;
    const struct acpi_header *table = x86_map_acpi(address, length);
    if (table && (table->length != length || !checksum_ok(table, length))) {
        iounmap(table);
        return NULL;
    }
    return table;
}

static size_t mcfg_allocation_count(size_t length)
{
    const size_t entry_size = sizeof(struct acpi_mcfg_allocation);

    if (length < sizeof(struct acpi_mcfg) || (length - sizeof(struct acpi_mcfg)) % entry_size)
        return 0;
    size_t count = (length - sizeof(struct acpi_mcfg)) / entry_size;

    return count <= HW_MAX_PCI_HOSTS ? count : 0;
}

struct acpi_tables {
    const struct acpi_header *root, *madt, *hpet, *mcfg, *dmar, *fadt;
    bool use_xsdt;
    bool dma_unverified;
};

static const char *find_tables(const struct x86_boot_info *info, struct acpi_tables *tables,
                               struct hw_info *hw)
{
    struct acpi_rsdp rsdp = {0};
    if (!read_rsdp(info->rsdp, &rsdp))
        return "invalid RSDP";
    hw->firmware_blob = (struct hw_mem_range){info->rsdp, info->rsdp + rsdp.length};

    bool use_xsdt = rsdp.revision >= 2 && rsdp.xsdt_address;
    uint64_t address = use_xsdt ? rsdp.xsdt_address : rsdp.rsdt_address;
    size_t entry_size = use_xsdt ? sizeof(uint64_t) : sizeof(uint32_t);
    struct acpi_header header;

    if (!read_acpi(address, &header, sizeof(header)) ||
        memcmp(header.signature, use_xsdt ? "XSDT" : "RSDT", 4))
        return "invalid ACPI root table signature or address";
    const struct acpi_header *root = map_sdt(address, header.length);
    tables->root = root;
    tables->use_xsdt = use_xsdt;
    if (!root || (root->length - sizeof(*root)) % entry_size)
        return "invalid ACPI root table length or checksum";

    /* The root table's OEM table ID is the available ACPI platform identifier. */
    size_t model_len = sizeof(root->oem_table_id);

    while (model_len && root->oem_table_id[model_len - 1] == ' ')
        model_len--;
    hwinfo_set_model(hw, root->oem_table_id, model_len);

    bool mcfg_seen = false, dmar_seen = false;

    for (size_t offset = sizeof(*root); offset < root->length; offset += entry_size) {
        uint64_t table_address = 0;

        memcpy(&table_address, (const uint8_t *)root + offset, entry_size);
        if (!table_address) {
            tables->dma_unverified = true;
            continue;
        }
        if (!read_acpi(table_address, &header, sizeof(header))) {
            pr_warn("Minux: cannot read ACPI table at 0x%llx\n", (unsigned long long)table_address);
            tables->dma_unverified = true;
            continue;
        }
        if (!tables->madt && memcmp(header.signature, "APIC", 4) == 0) {
            tables->madt = map_sdt(table_address, header.length);
            if (!tables->madt || tables->madt->length < sizeof(struct acpi_madt))
                return "invalid MADT length or checksum";
        } else if (!tables->hpet && memcmp(header.signature, "HPET", 4) == 0) {
            tables->hpet = map_sdt(table_address, header.length);
            if (!tables->hpet || tables->hpet->length < sizeof(struct acpi_hpet))
                return "invalid HPET table length or checksum";
        } else if (memcmp(header.signature, "MCFG", 4) == 0) {
            if (mcfg_seen) {
                iounmap(tables->mcfg);
                tables->mcfg = NULL;
                pr_warn("Minux: duplicate ACPI MCFG table\n");
            } else {
                mcfg_seen = true;
                if (mcfg_allocation_count(header.length))
                    tables->mcfg = map_sdt(table_address, header.length);
                if (!tables->mcfg)
                    pr_warn("Minux: invalid or unsupported MCFG length or checksum\n");
            }
        } else if (memcmp(header.signature, "DMAR", 4) == 0) {
            if (dmar_seen) {
                tables->dma_unverified = true;
                pr_warn("Minux: duplicate ACPI DMAR table\n");
            } else {
                dmar_seen = true;
                tables->dmar = map_sdt(table_address, header.length);
                if (!tables->dmar || tables->dmar->length < sizeof(struct acpi_dmar)) {
                    tables->dma_unverified = true;
                    pr_warn("Minux: invalid ACPI DMAR length or checksum\n");
                }
            }
        } else if (!tables->fadt && memcmp(header.signature, "FACP", 4) == 0) {
            if (header.length >= sizeof(struct acpi_fadt_v1))
                tables->fadt = map_sdt(table_address, header.length);
            if (!tables->fadt)
                pr_warn("Minux: invalid ACPI FADT length or checksum\n");
        } else if (memcmp(header.signature, "IVRS", 4) == 0) {
            tables->dma_unverified = true;
            pr_warn("Minux: AMD IOMMU translation state is unsupported\n");
        }
    }
    if (!mcfg_seen)
        pr_info("Minux: ACPI MCFG table missing\n");
    if (!tables->madt)
        return "MADT missing";
    return tables->hpet ? NULL : "HPET table missing";
}

/* Direct PCI DMA uses RAM physical addresses. Inspect every reported VT-d
 * remapping unit without changing its firmware configuration.
 */
static bool vtd_direct_dma(const struct acpi_tables *tables)
{
    if (tables->dma_unverified) {
        pr_warn("Minux: cannot verify firmware DMA remapping state\n");
        return false;
    }
    const struct acpi_header *dmar = tables->dmar;

    if (!dmar) {
        pr_info("Minux: ACPI DMAR absent, direct DMA available\n");
        return true;
    }

    bool direct = true;
    unsigned int units = 0;

    for (size_t offset = sizeof(struct acpi_dmar); offset < dmar->length;) {
        const struct acpi_dmar_record *record = (const void *)((const uint8_t *)dmar + offset);

        if (dmar->length - offset < sizeof(*record) || record->length < sizeof(*record) ||
            record->length > dmar->length - offset)
            goto invalid;
        offset += record->length;
        if (record->type != DMAR_DRHD)
            continue;
        if (record->length < sizeof(struct acpi_dmar_drhd))
            goto invalid;

        const struct acpi_dmar_drhd *drhd = (const void *)record;
        uint64_t address = drhd->address;

        if (!address || address % PAGE_SIZE)
            goto invalid;
        uintptr_t regs = (uintptr_t)ioremap(address, VTD_GSTS + sizeof(u32));

        if (!regs) {
            pr_warn("Minux: cannot map VT-d registers at 0x%llx\n", (u64)address);
            return false;
        }
        u32 version = mmio_read32(regs + VTD_VERSION);
        u32 status = mmio_read32(regs + VTD_GSTS);

        iounmap((const volatile void *)regs);
        if (!(version & 0xf0) || status == ~0U || version == ~0U) {
            pr_warn("Minux: unreadable VT-d registers at 0x%llx (VER=%08x GSTS=%08x)\n",
                    (u64)address, version, status);
            return false;
        }
        pr_info("Minux: VT-d segment=%u base=0x%llx GSTS=%08x translation=%s\n",
                drhd->segment, (u64)address, status, status & VTD_GSTS_TES ? "on" : "off");
        if (status & VTD_GSTS_TES)
            direct = false;
        units++;
    }
    if (!units)
        goto invalid;
    if (!direct)
        pr_warn("Minux: VT-d DMA remapping enabled\n");
    return direct;

invalid:
    pr_warn("Minux: invalid DMAR remapping hardware records\n");
    return false;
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

static const char *map_ioapics(const struct acpi_madt *madt,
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

        volatile void *mmio = ioremap(address, PAGE_SIZE);

        if (!mmio)
            return "cannot map I/O APIC registers as UC";
        unsigned int count = x86_ioapic_mask_all(mmio);

        if (!count) {
            iounmap(mmio);
            return "invalid I/O APIC redirection count";
        }
        if (platform->com1_gsi < gsi_base || platform->com1_gsi - gsi_base >= count) {
            iounmap(mmio);
            continue;
        }
        if (platform->com1_ioapic) {
            iounmap(mmio);
            return "multiple I/O APICs claim the COM1 GSI";
        }
        platform->com1_ioapic = mmio;
        platform->com1_pin = platform->com1_gsi - gsi_base;
    }
    return platform->com1_ioapic ? NULL : "no I/O APIC route for COM1";
}

static const char *init_controllers(const struct acpi_madt *madt, const struct acpi_hpet *hpet,
                                    struct x86_acpi_platform *platform, struct hw_info *hw)
{
    platform->legacy_pic = (madt->flags & MADT_PCAT_COMPAT) != 0;
    platform->hpet_base = hpet->address;
    if (!madt_routes(madt, platform))
        return "invalid MADT interrupt records";
    uint64_t lapic_base = platform->lapic_base;
    uint64_t hpet_base = platform->hpet_base;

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

    platform->lapic = ioremap(lapic_base, PAGE_SIZE);

    if (!platform->lapic)
        return "cannot map local APIC registers as UC";

    uint32_t apic_id = platform->lapic[LAPIC_ID / sizeof(uint32_t)] >> 24;

    if (!hwinfo_add_cpu(hw, apic_id, true, true))
        return "cannot record boot CPU APIC ID";

    platform->hpet = ioremap(hpet_base, HPET_REGISTER_SPACE);

    if (!platform->hpet)
        return "cannot map HPET registers as UC";

    uint64_t hpet_caps = *platform->hpet;
    uint32_t period = hpet_caps >> 32;

    if (!(uint8_t)hpet_caps || !period || period > HPET_MAX_PERIOD_FS)
        return "invalid HPET capabilities";

    uint64_t config_end = HPET_TIMER_CONFIG(x86_hpet_timer_count(hpet_caps) - 1) + sizeof(uint64_t);

    /* Keep the mapping that covers all advertised comparators. */
    uint64_t hpet_size = HPET_REGISTER_SPACE;
    if (config_end > hpet_size) {
        hpet_size = config_end;
        if (hpet_base > UINT64_MAX - hpet_size ||
            (hpet_base < lapic_base + PAGE_SIZE && lapic_base < hpet_base + hpet_size))
            return "invalid HPET comparator range";
        iounmap(platform->hpet);
        platform->hpet = ioremap(hpet_base, hpet_size);
        if (!platform->hpet)
            return "cannot map all HPET comparator registers";
    }
    platform->apic_id = apic_id;
    platform->hpet_period_fs = period;
    return map_ioapics(madt, hpet_size, platform);
}

static bool find_s5_in_table_addr(uint64_t address, const char *sig, uint8_t *slp_typa, uint8_t *slp_typb)
{
    struct acpi_header header;

    if (!address || !read_acpi(address, &header, sizeof(header)) || memcmp(header.signature, sig, 4) != 0)
        return false;
    const struct acpi_header *table = map_sdt(address, header.length);

    if (!table)
        return false;
    bool found = x86_aml_find_s5((const uint8_t *)(table + 1), header.length - sizeof(*table),
                                slp_typa, slp_typb);

    iounmap(table);
    return found;
}

static bool find_s5_in_ssdts(const struct acpi_tables *tables, uint8_t *slp_typa, uint8_t *slp_typb)
{
    const struct acpi_header *root = tables->root;
    size_t entry_size = tables->use_xsdt ? sizeof(uint64_t) : sizeof(uint32_t);

    for (size_t offset = sizeof(*root); offset < root->length; offset += entry_size) {
        uint64_t table_address = 0;

        memcpy(&table_address, (const uint8_t *)root + offset, entry_size);
        if (find_s5_in_table_addr(table_address, "SSDT", slp_typa, slp_typb))
            return true;
    }
    return false;
}

static bool init_acpi_reg(struct x86_acpi_reg *out, struct acpi_gas gas,
                          uint32_t legacy_port, size_t width_bytes)
{
    *out = (struct x86_acpi_reg){0};
    if (gas.address) {
        if (gas.bit_offset)
            return false;
        if (gas.address_space == ACPI_SYSTEM_IO) {
            if (gas.address > UINT16_MAX)
                return false;
            out->valid = true;
            out->port = (uint16_t)gas.address;
            out->phys = gas.address;
            return true;
        }
        if (gas.address_space == ACPI_SYSTEM_MEMORY) {
            if (gas.address % width_bytes)
                return false;
            volatile void *mmio = ioremap(gas.address, width_bytes);

            if (!mmio)
                return false;
            out->valid = true;
            out->is_mmio = true;
            out->mmio = mmio;
            out->phys = gas.address;
            return true;
        }
        return false;
    }
    if (legacy_port && legacy_port <= UINT16_MAX) {
        out->valid = true;
        out->port = (uint16_t)legacy_port;
        out->phys = legacy_port;
        return true;
    }
    return false;
}

static void parse_fadt(const struct acpi_tables *tables, struct x86_acpi_platform *platform)
{
    const struct acpi_header *header = tables->fadt;

    if (!header) {
        pr_info("Minux: ACPI FADT table missing\n");
        return;
    }
    struct acpi_fadt_v1 v1;

    memcpy(&v1, header, sizeof(v1));
    size_t length = header->length;

    /* Reset register (ACPI 2.0+). */
    if ((v1.flags & FADT_RESET_REG_SUP) &&
        length >= offsetof(struct acpi_fadt, reset_value) + sizeof(uint8_t)) {
        struct acpi_gas reset_gas;
        uint8_t reset_value;

        memcpy(&reset_gas, (const uint8_t *)header + offsetof(struct acpi_fadt, reset_reg), sizeof(reset_gas));
        memcpy(&reset_value, (const uint8_t *)header + offsetof(struct acpi_fadt, reset_value), sizeof(reset_value));
        if ((reset_gas.bit_width == 8 || reset_gas.bit_width == 0) &&
            init_acpi_reg(&platform->reset_reg, reset_gas, 0, sizeof(uint8_t))) {
            platform->reset_value = reset_value;
            pr_info("Minux: ACPI FADT: reset=%s:0x%llx val=0x%02x\n",
                    platform->reset_reg.is_mmio ? "mmio" : "io",
                    (unsigned long long)platform->reset_reg.phys, platform->reset_value);
        }
    }

    if (v1.flags & FADT_HW_REDUCED_ACPI) {
        pr_warn("Minux: ACPI FADT is hardware-reduced; legacy S5 poweroff unavailable\n");
        return;
    }
    if (v1.smi_cmd <= UINT16_MAX) {
        platform->smi_cmd = (uint16_t)v1.smi_cmd;
        platform->acpi_enable = v1.acpi_enable;
    }
    if (v1.pm1_cnt_len < sizeof(uint16_t))
        return;

    struct acpi_gas x_pm1a = {0}, x_pm1b = {0};

    if (length >= offsetof(struct acpi_fadt, x_pm1a_cnt_blk) + sizeof(x_pm1a))
        memcpy(&x_pm1a, (const uint8_t *)header + offsetof(struct acpi_fadt, x_pm1a_cnt_blk), sizeof(x_pm1a));
    if (length >= offsetof(struct acpi_fadt, x_pm1b_cnt_blk) + sizeof(x_pm1b))
        memcpy(&x_pm1b, (const uint8_t *)header + offsetof(struct acpi_fadt, x_pm1b_cnt_blk), sizeof(x_pm1b));

    if (!init_acpi_reg(&platform->pm1a_cnt, x_pm1a, v1.pm1a_cnt_blk, sizeof(uint16_t)))
        return;
    if ((x_pm1b.address || v1.pm1b_cnt_blk) &&
        !init_acpi_reg(&platform->pm1b_cnt, x_pm1b, v1.pm1b_cnt_blk, sizeof(uint16_t)))
        return;

    uint64_t dsdt_addr = v1.dsdt;

    if (length >= offsetof(struct acpi_fadt, x_dsdt) + sizeof(uint64_t)) {
        uint64_t x_dsdt = 0;

        memcpy(&x_dsdt, (const uint8_t *)header + offsetof(struct acpi_fadt, x_dsdt), sizeof(x_dsdt));
        if (x_dsdt)
            dsdt_addr = x_dsdt;
    }
    if (!find_s5_in_table_addr(dsdt_addr, "DSDT", &platform->slp_typa, &platform->slp_typb) &&
        !find_s5_in_ssdts(tables, &platform->slp_typa, &platform->slp_typb)) {
        pr_warn("Minux: ACPI _S5 sleep package not found in DSDT/SSDT\n");
        return;
    }
    platform->has_poweroff = true;
    pr_info("Minux: ACPI FADT: poweroff=%s:0x%llx slp_typ=%u/%u\n",
            platform->pm1a_cnt.is_mmio ? "mmio" : "io",
            (unsigned long long)platform->pm1a_cnt.phys, platform->slp_typa, platform->slp_typb);
}

static void wait_ms(uint64_t ms)
{
    u64 start = monotonic_time_ns();
    u64 timeout = ms * 1000000ULL;

    for (unsigned int i = 0; i < 10000000U; i++) {
        if (start && monotonic_time_ns() - start >= timeout)
            break;
        __asm__ volatile("pause");
    }
}

static uint16_t acpi_reg_read16(const struct x86_acpi_reg *reg)
{
    return reg->is_mmio ? mmio_read16((uintptr_t)reg->mmio) : x86_inw(reg->port);
}

static void acpi_reg_write16(const struct x86_acpi_reg *reg, uint16_t value)
{
    if (reg->is_mmio)
        mmio_write16((uintptr_t)reg->mmio, value);
    else
        x86_outw(reg->port, value);
}

static void acpi_reg_write8(const struct x86_acpi_reg *reg, uint8_t value)
{
    if (reg->is_mmio)
        mmio_write8((uintptr_t)reg->mmio, value);
    else
        x86_outb(reg->port, value);
}

int x86_acpi_prepare_power_off(const struct x86_acpi_platform *platform)
{
    if (!platform || !platform->has_poweroff || !platform->pm1a_cnt.valid)
        return -ENOTSUP;
    if (acpi_reg_read16(&platform->pm1a_cnt) & ACPI_PM1_SCI_EN)
        return 0;
    if (!platform->smi_cmd || !platform->acpi_enable)
        return -ENOTSUP;

    x86_outb(platform->smi_cmd, platform->acpi_enable);
    u64 start = monotonic_time_ns();

    /* Bound the poll even when the clock is unavailable during early panic. */
    for (unsigned int i = 0; i < 10000000U; i++) {
        if (acpi_reg_read16(&platform->pm1a_cnt) & ACPI_PM1_SCI_EN)
            return 0;
        if (monotonic_time_ns() - start >= NSEC_PER_SEC)
            break;
        __asm__ volatile("pause");
    }
    return -ETIMEDOUT;
}

static void enter_s5(const struct x86_acpi_reg *reg, uint8_t type)
{
    uint16_t value = acpi_reg_read16(reg) & ~ACPI_PM1_SLP_TYP_MASK;

    acpi_reg_write16(reg, value | (type << ACPI_PM1_SLP_TYP_SHIFT) | ACPI_PM1_SLP_EN);
}

void x86_acpi_power_off(const struct x86_acpi_platform *platform)
{
    /* Panic may bypass the syscall's preflight. */
    if (x86_acpi_prepare_power_off(platform))
        return;

    enter_s5(&platform->pm1a_cnt, platform->slp_typa);
    if (platform->pm1b_cnt.valid)
        enter_s5(&platform->pm1b_cnt, platform->slp_typb);

    wait_ms(200);
}

void x86_acpi_restart(const struct x86_acpi_platform *platform)
{
    /* 1. Standard ACPI FADT reset register (I/O port or MMIO). */
    if (platform && platform->reset_reg.valid) {
        acpi_reg_write8(&platform->reset_reg, platform->reset_value);
        wait_ms(100);
    }

    /* 2. Intel ICH/PCH reset control port (0xCF9): full system reset. */
    uint8_t cf9 = x86_inb(0x0cf9) & ~0x06U;

    x86_outb(0x0cf9, cf9 | 0x02U);
    wait_ms(10);
    x86_outb(0x0cf9, cf9 | 0x06U);
    wait_ms(100);

    /* 3. Legacy 8042 keyboard controller CPU reset pulse. */
    for (unsigned int i = 0; i < 100000U; i++) {
        if (!(x86_inb(0x64) & 0x02U))
            break;
        __asm__ volatile("pause");
    }
    x86_outb(0x64, 0xfe);
    wait_ms(100);
}

const char *x86_acpi_init(const struct x86_boot_info *info, struct x86_acpi_platform *platform,
                          struct hw_info *hw)
{
    struct acpi_tables tables = {0};
    struct x86_acpi_platform discovered = {0};
    const char *error = find_tables(info, &tables, hw);

    if (!error && tables.mcfg) {
        if (parse_mcfg(tables.mcfg, hw))
            pr_info("Minux: ACPI MCFG: %u ECAM windows\n", hw->nr_pci_hosts);
        else
            pr_warn("Minux: invalid MCFG allocations\n");
    }
    if (!error) {
        discovered.direct_dma = vtd_direct_dma(&tables);
        parse_fadt(&tables, &discovered);
        error = init_controllers((const void *)tables.madt, (const void *)tables.hpet, &discovered, hw);
    }
    iounmap(tables.fadt);
    iounmap(tables.dmar);
    iounmap(tables.mcfg);
    iounmap(tables.hpet);
    iounmap(tables.madt);
    iounmap(tables.root);
    if (error) {
        iounmap(discovered.pm1b_cnt.mmio);
        iounmap(discovered.pm1a_cnt.mmio);
        iounmap(discovered.reset_reg.mmio);
        iounmap(discovered.com1_ioapic);
        iounmap(discovered.hpet);
        iounmap(discovered.lapic);
        return error;
    }
    *platform = discovered;
    return NULL;
}
