#include <minux/byteorder.h>
#include <minux/hwinfo.h>
#include <minux/errno.h>
#include <minux/ioremap.h>
#include <minux/limits.h>
#include <minux/pci.h>
#include <minux/printk.h>

#define PCI_MAX_DEVICES       256
#define PCI_MAX_BUSES         256
#define PCI_SLOTS_PER_BUS     32
#define PCI_FUNCTIONS_PER_SLOT 8
#define PCI_ECAM_SLOT_SHIFT   15
#define PCI_ECAM_FUNC_SHIFT   12

#define PCI_ID                0x00
#define PCI_CLASS_REVISION    0x08
#define PCI_HEADER            0x0c
#define PCI_BAR0              0x10
#define PCI_BUS_NUMBERS       0x18
#define PCI_SUBSYSTEM_ID      0x2c
#define PCI_CAP_PTR           0x34
#define PCI_HEADER_TYPE_MASK  0x7f
#define PCI_HEADER_ENDPOINT   0x00
#define PCI_HEADER_BRIDGE     0x01
#define PCI_HEADER_MULTI      0x80
#define PCI_STATUS_CAP_LIST   (1U << 4)

#define PCI_BAR_IO_SPACE      0x01U
#define PCI_BAR_MEM_TYPE_MASK 0x06U
#define PCI_BAR_MEM_TYPE_32   0x00U
#define PCI_BAR_MEM_TYPE_1M   0x02U
#define PCI_BAR_MEM_TYPE_64   0x04U
#define PCI_BAR_PREFETCH      0x08U

#define PCI_CAP_PM            0x01
#define PCI_CAP_MSI           0x05
#define PCI_CAP_EXP           0x10
#define PCI_CAP_MSIX          0x11
#define PCI_CLASS_ETHERNET    0x0200

static struct pci_device devices[PCI_MAX_DEVICES];
static unsigned int nr_devices;

static struct pci_ecam windows[HW_MAX_PCI_HOSTS];
static unsigned int nr_windows;

const struct pci_ecam *pci_get_ecam(unsigned int index)
{
	return index < nr_windows ? &windows[index] : NULL;
}

struct pci_scan {
	const struct pci_ecam *window;
	bool visited[PCI_MAX_BUSES];
	u8 pending[PCI_MAX_BUSES];
	unsigned int next, count;
};

static u32 ecam_read32(const volatile u8 *config, unsigned int offset)
{
	return le32_to_cpu(*(const volatile u32 *)(config + offset));
}

u16 pci_read_config16(const struct pci_device *dev, unsigned int offset)
{
	if (!dev || !dev->config || offset >= PCI_CONFIG_SIZE || (offset & 1))
		return (u16)~0U;
	return le16_to_cpu(*(const volatile u16 *)(dev->config + offset));
}

u32 pci_read_config32(const struct pci_device *dev, unsigned int offset)
{
	if (!dev || !dev->config || offset >= PCI_CONFIG_SIZE || (offset & 3))
		return ~0U;
	return ecam_read32(dev->config, offset);
}

bool pci_write_config16(const struct pci_device *dev, unsigned int offset, u16 value)
{
	if (!dev || !dev->config || offset >= PCI_CONFIG_SIZE || (offset & 1))
		return false;
	*(volatile u16 *)(dev->config + offset) = cpu_to_le16(value);
	return pci_read_config16(dev, offset) == value;
}

bool pci_set_command(const struct pci_device *dev, u16 command)
{
	/* Use a 16-bit access: adjacent PCI Status bits can be write-one-to-clear. */
	return pci_write_config16(dev, PCI_COMMAND, command);
}

static void write_config32(const struct pci_device *dev, unsigned int offset, u32 value)
{
	*(volatile u32 *)(dev->config + offset) = cpu_to_le32(value);
}

bool pci_probe_mem_bar_size(const struct pci_device *dev, unsigned int index, u64 *size)
{
	if (!dev || !dev->config || !size || index >= PCI_MAX_BARS)
		return false;
	const struct pci_bar *bar = &dev->bars[index];
	bool is64 = bar->type == PCI_BAR_MEM64;
	unsigned int offset = PCI_BAR0 + index * 4;
	u32 low, high = 0, mask_low, mask_high = 0;
	u64 address, length;
	u16 command = pci_read_config16(dev, PCI_COMMAND);

	if (!bar->address || (bar->type != PCI_BAR_MEM32 && !is64) ||
	    (is64 && index + 1 >= PCI_MAX_BARS) || command == (u16)~0U ||
	    (command & PCI_COMMAND_MASTER))
		return false;
	low = pci_read_config32(dev, offset);
	if (is64)
		high = pci_read_config32(dev, offset + 4);
	address = ((u64)high << 32) | (low & ~0xfU);
	if (address != bar->address)
		return false;

	/* The size mask is obtained with address decoding disabled. Restore the
	 * assigned BAR before restoring the original PCI Command register.
	 */
	if (!pci_set_command(dev, command & ~(PCI_COMMAND_IO | PCI_COMMAND_MEMORY))) {
		pci_set_command(dev, command);
		return false;
	}
	write_config32(dev, offset, ~0U);
	if (is64)
		write_config32(dev, offset + 4, ~0U);
	mask_low = pci_read_config32(dev, offset);
	if (is64)
		mask_high = pci_read_config32(dev, offset + 4);
	if (is64)
		write_config32(dev, offset + 4, high);
	write_config32(dev, offset, low);
	if (pci_read_config32(dev, offset) != low ||
	    (is64 && pci_read_config32(dev, offset + 4) != high)) {
		pr_warn("pci: " PCI_BDF_FMT " BAR%u restore failed, address decoding disabled\n",
			PCI_BDF(dev), index);
		return false;
	}
	if (!pci_set_command(dev, command) || (mask_low & 0xfU) != (low & 0xfU))
		return false;
	if (is64)
		length = 0ULL - (((u64)mask_high << 32) | (mask_low & ~0xfU));
	else
		length = (u32)(0U - (mask_low & ~0xfU));
	if (!length || (length & (length - 1)) || address % length || address > ULLONG_MAX - length)
		return false;
	*size = length;
	return true;
}

const struct pci_device *pci_get_device(unsigned int index)
{
	return index < nr_devices ? &devices[index] : NULL;
}

static void read_bars(struct pci_device *dev, unsigned int count)
{
	for (unsigned int i = 0; i < count; i++) {
		struct pci_bar *bar = &dev->bars[i];
		u32 low = pci_read_config32(dev, PCI_BAR0 + i * 4);
		u32 type = low & PCI_BAR_MEM_TYPE_MASK;

		/* A zero dword may be either unimplemented or an unassigned BAR. */
		if (!low || low == ~0U)
			continue;
		if (low & PCI_BAR_IO_SPACE) {
			bar->type = PCI_BAR_IO;
			bar->address = low & ~3U;
			continue;
		}
		switch (type) {
		case PCI_BAR_MEM_TYPE_32:
			bar->type = PCI_BAR_MEM32;
			break;
		case PCI_BAR_MEM_TYPE_1M:
			bar->type = PCI_BAR_MEM1M;
			break;
		case PCI_BAR_MEM_TYPE_64:
			if (i + 1 == count) {
				pr_warn("pci: " PCI_BDF_FMT " truncated 64-bit BAR%u\n", PCI_BDF(dev), i);
				continue;
			}
			bar->type = PCI_BAR_MEM64;
			bar->address = (u64)pci_read_config32(dev, PCI_BAR0 + (i + 1) * 4) << 32;
			i++; /* The following dword is the upper half, not another BAR. */
			break;
		default:
			pr_warn("pci: " PCI_BDF_FMT " invalid memory BAR%u type\n", PCI_BDF(dev), i);
			continue;
		}
		bar->address |= low & ~0xfU;
		bar->prefetchable = (low & PCI_BAR_PREFETCH) != 0;
	}
}

static void read_capabilities(struct pci_device *dev)
{
	u64 visited = 0;
	u8 pos;

	if (!(dev->status & PCI_STATUS_CAP_LIST))
		return;
	pos = pci_read_config32(dev, PCI_CAP_PTR) & 0xff;
	while (pos) {
		/* Standard capability headers occupy aligned dwords in the first 256 bytes. */
		if (pos < 0x40 || (pos & 3) || (visited & (1ULL << (pos / 4)))) {
			pr_warn("pci: " PCI_BDF_FMT " invalid capability list at 0x%02x\n", PCI_BDF(dev), pos);
			return;
		}
		visited |= 1ULL << (pos / 4);
		u32 header = pci_read_config32(dev, pos);

		if (header == ~0U) {
			pr_warn("pci: " PCI_BDF_FMT " unreadable capability at 0x%02x\n", PCI_BDF(dev), pos);
			return;
		}
		switch (header & 0xff) {
		case PCI_CAP_PM:
			dev->pm_cap = pos;
			break;
		case PCI_CAP_MSI:
			dev->msi_cap = pos;
			break;
		case PCI_CAP_MSIX:
			dev->msix_cap = pos;
			break;
		case PCI_CAP_EXP:
			dev->pcie_cap = pos;
			break;
		}
		pos = (header >> 8) & 0xff;
	}
}

static struct pci_device *read_device(u16 segment, u8 bus, u8 slot, u8 function,
				     volatile u8 *config, u32 id)
{
	if (nr_devices == PCI_MAX_DEVICES) {
		pr_warn("pci: device table full (%u functions)\n", PCI_MAX_DEVICES);
		return NULL;
	}
	struct pci_device *dev = &devices[nr_devices++];
	*dev = (struct pci_device){
		.segment = segment,
		.bus = bus,
		.slot = slot,
		.function = function,
		.vendor_id = id & 0xffff,
		.device_id = id >> 16,
		.config = config,
	};
	u32 command_status = pci_read_config32(dev, PCI_COMMAND);
	u32 class_revision = pci_read_config32(dev, PCI_CLASS_REVISION);
	u8 header_type;

	dev->command = command_status & 0xffff;
	dev->status = command_status >> 16;
	dev->revision = class_revision & 0xff;
	dev->class_code = class_revision >> 8;
	dev->header_type = (pci_read_config32(dev, PCI_HEADER) >> 16) & 0xff;
	header_type = dev->header_type & PCI_HEADER_TYPE_MASK;
	if (header_type == PCI_HEADER_ENDPOINT) {
		u32 subsystem = pci_read_config32(dev, PCI_SUBSYSTEM_ID);

		dev->subsystem_vendor = subsystem & 0xffff;
		dev->subsystem_device = subsystem >> 16;
		read_bars(dev, PCI_MAX_BARS);
		read_capabilities(dev);
	} else if (header_type == PCI_HEADER_BRIDGE) {
		u32 buses = pci_read_config32(dev, PCI_BUS_NUMBERS);

		dev->primary_bus = buses & 0xff;
		dev->secondary_bus = (buses >> 8) & 0xff;
		dev->subordinate_bus = (buses >> 16) & 0xff;
		read_bars(dev, 2);
		read_capabilities(dev);
	}
	return dev;
}

static void queue_bus(struct pci_scan *scan, u8 bus)
{
	if (scan->visited[bus])
		return;
	scan->visited[bus] = true;
	scan->pending[scan->count++] = bus;
}

static void follow_bridge(struct pci_scan *scan, const struct pci_device *dev)
{
	if ((dev->header_type & PCI_HEADER_TYPE_MASK) != PCI_HEADER_BRIDGE)
		return;
	if (!dev->secondary_bus && !dev->subordinate_bus)
		return; /* The firmware has not configured a downstream bus. */
	if (dev->primary_bus != dev->bus || dev->secondary_bus <= dev->primary_bus ||
	    dev->secondary_bus > dev->subordinate_bus) {
		pr_warn("pci: " PCI_BDF_FMT " invalid bridge bus numbers\n", PCI_BDF(dev));
		return;
	}
	/* A segment can have several MCFG windows. Each window scans its own buses. */
	if (dev->secondary_bus <= scan->window->host->bus_end)
		queue_bus(scan, dev->secondary_bus);
}

static bool scan_bus(struct pci_scan *scan, u8 bus)
{
	const struct hw_pci_host *host = scan->window->host;
	volatile u8 *base = scan->window->base + (bus - host->bus_start) * PCI_ECAM_BUS_SIZE;

	for (unsigned int slot = 0; slot < PCI_SLOTS_PER_BUS; slot++) {
		unsigned int functions = 1;

		for (unsigned int fn = 0; fn < functions; fn++) {
			volatile u8 *config = base + (slot << PCI_ECAM_SLOT_SHIFT) + (fn << PCI_ECAM_FUNC_SHIFT);
			u32 id = ecam_read32(config, PCI_ID);
			u16 vendor = id & 0xffff;

			if (vendor == 0xffff || !vendor)
				continue;
			struct pci_device *dev = read_device(host->segment, bus, slot, fn, config, id);

			if (!dev)
				return false;
			if (fn == 0 && (dev->header_type & PCI_HEADER_MULTI))
				functions = PCI_FUNCTIONS_PER_SLOT;
			follow_bridge(scan, dev);
		}
	}
	return true;
}

int pci_scan_ecam(const struct hw_pci_host *host)
{
	if (!host || host->access != HW_PCI_ACCESS_ECAM || host->bus_start > host->bus_end ||
	    host->ecam_size < (host->bus_end - host->bus_start + 1) * PCI_ECAM_BUS_SIZE)
		return -EINVAL;
	if (nr_windows == HW_MAX_PCI_HOSTS)
		return -ENOSPC;
	volatile u8 *base = ioremap(host->ecam_base, host->ecam_size);
	if (!base) {
		pr_warn("pci: cannot map ECAM at 0x%llx size=0x%llx\n", host->ecam_base, host->ecam_size);
		return -EIO;
	}

	/* Even a partial scan publishes devices whose config pointers borrow this mapping. */
	struct pci_ecam *window = &windows[nr_windows++];
	*window = (struct pci_ecam){ .host = host, .base = base };
	struct pci_scan scan = { .window = window };

	/*
	 * Follow configured bridges first. Without ACPI AML root bridge discovery,
	 * also check the remaining buses in the MCFG window for additional roots.
	 */
	for (unsigned int bus = host->bus_start; bus <= host->bus_end; bus++) {
		queue_bus(&scan, bus);
		while (scan.next < scan.count) {
			if (!scan_bus(&scan, scan.pending[scan.next++]))
				return -ENOSPC;
		}
	}
	return 0;
}

static const char *bar_type_name(enum pci_bar_type type)
{
	/* Inline strings keep the early x86 kernel free of dynamic relocations. */
	static const char names[][6] = {
		[PCI_BAR_NONE] = "none",
		[PCI_BAR_IO] = "io",
		[PCI_BAR_MEM32] = "mem32",
		[PCI_BAR_MEM64] = "mem64",
		[PCI_BAR_MEM1M] = "mem1m",
	};

	return names[type];
}

void pci_dump(void)
{
	unsigned int bridges = 0, ethernet = 0;
	const struct pci_device *dev;

	for (unsigned int i = 0; (dev = pci_get_device(i)); i++) {
		u8 header_type = dev->header_type & PCI_HEADER_TYPE_MASK;

		pr_info("pci: " PCI_BDF_FMT " [%04x:%04x] class=%06x rev=%02x hdr=%02x command=%04x\n",
			PCI_BDF(dev), dev->vendor_id, dev->device_id, dev->class_code,
			dev->revision, dev->header_type, dev->command);
		if (header_type == PCI_HEADER_ENDPOINT)
			pr_info("pci: " PCI_BDF_FMT " subsystem=[%04x:%04x]\n", PCI_BDF(dev),
				dev->subsystem_vendor, dev->subsystem_device);
		if (header_type == PCI_HEADER_BRIDGE) {
			bridges++;
			pr_info("pci: " PCI_BDF_FMT " bridge primary=%02x secondary=%02x subordinate=%02x\n",
				PCI_BDF(dev), dev->primary_bus, dev->secondary_bus, dev->subordinate_bus);
		}
		if ((dev->class_code >> 8) == PCI_CLASS_ETHERNET)
			ethernet++;
		for (unsigned int bar = 0; bar < PCI_MAX_BARS; bar++) {
			const struct pci_bar *resource = &dev->bars[bar];

			if (resource->type != PCI_BAR_NONE)
				pr_info("pci: " PCI_BDF_FMT " BAR%u %s addr=0x%llx prefetch=%u\n", PCI_BDF(dev),
					bar, bar_type_name(resource->type), resource->address, resource->prefetchable);
		}
		if ((header_type == PCI_HEADER_ENDPOINT || header_type == PCI_HEADER_BRIDGE) &&
		    (dev->status & PCI_STATUS_CAP_LIST))
			pr_info("pci: " PCI_BDF_FMT " caps pm=%02x msi=%02x msix=%02x pcie=%02x\n", PCI_BDF(dev),
				dev->pm_cap, dev->msi_cap, dev->msix_cap, dev->pcie_cap);
	}
	pr_info("pci: %u functions, %u bridges, %u Ethernet controllers\n", nr_devices, bridges, ethernet);
}
