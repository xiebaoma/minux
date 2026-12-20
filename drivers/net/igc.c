#include <minux/byteorder.h>
#include <minux/igc.h>
#include <minux/pci.h>
#include <minux/printk.h>

#define IGC_VENDOR_INTEL  0x8086
#define IGC_DEVICE_I226_V 0x125c
#define IGC_CLASS_ETHERNET 0x0200

#define PCI_PMCSR         4U
#define PCI_PM_STATE_MASK 3U

#define IGC_CTRL          0x0000
#define IGC_STATUS        0x0008
#define IGC_EECD          0x0010
#define IGC_RAL0          0x5400
#define IGC_RAH0          0x5404

#define IGC_RAH_AV        (1U << 31)
#define IGC_STATUS_FD     (1U << 0)
#define IGC_STATUS_LU     (1U << 1)
#define IGC_STATUS_SPEED_100  (1U << 6)
#define IGC_STATUS_SPEED_1000 (1U << 7)
#define IGC_STATUS_SPEED_2500 (1U << 22)

static u32 igc_read32(const volatile u8 *regs, unsigned int offset)
{
	return le32_to_cpu(*(const volatile u32 *)(regs + offset));
}

static unsigned int link_speed(u32 status)
{
	if (status & IGC_STATUS_SPEED_1000)
		return status & IGC_STATUS_SPEED_2500 ? 2500 : 1000;
	return status & IGC_STATUS_SPEED_100 ? 100 : 10;
}

static bool igc_read_identity(const struct pci_device *dev, const volatile u8 *regs)
{
	u32 ctrl = igc_read32(regs, IGC_CTRL);
	u32 status = igc_read32(regs, IGC_STATUS);
	u32 rah = igc_read32(regs, IGC_RAH0);
	u32 ral = igc_read32(regs, IGC_RAL0);
	u8 mac[6] = {
		(u8)ral, (u8)(ral >> 8), (u8)(ral >> 16), (u8)(ral >> 24),
		(u8)rah, (u8)(rah >> 8),
	};
	bool valid_mac = (ral || (rah & 0xffff)) && !(mac[0] & 1);

	if (ctrl == ~0U || status == ~0U) {
		pr_warn("igc: " PCI_BDF_FMT " BAR0 registers inaccessible (CTRL=%08x STATUS=%08x)\n",
			PCI_BDF(dev), ctrl, status);
		return false;
	}
	/* The NVM loads the station address into RAR0. AV enables the Rx filter. */
	pr_info("igc: " PCI_BDF_FMT " MAC=%02x:%02x:%02x:%02x:%02x:%02x RAL0=%08x RAH0=%08x rar_av=%u\n",
		PCI_BDF(dev), mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], ral, rah, (rah & IGC_RAH_AV) != 0);
	if (!valid_mac)
		pr_warn("igc: " PCI_BDF_FMT " invalid MAC address (EECD=%08x)\n",
			PCI_BDF(dev), igc_read32(regs, IGC_EECD));
	if (status & IGC_STATUS_LU)
		pr_info("igc: " PCI_BDF_FMT " link=up speed=%uMb/s duplex=%s STATUS=%08x CTRL=%08x\n",
			PCI_BDF(dev), link_speed(status), status & IGC_STATUS_FD ? "full" : "half", status, ctrl);
	else
		pr_info("igc: " PCI_BDF_FMT " link=down STATUS=%08x CTRL=%08x\n", PCI_BDF(dev), status, ctrl);
	return valid_mac;
}

static bool igc_probe_one(const struct pci_device *dev, igc_map_mmio_fn map_mmio, const void *context)
{
	const struct pci_bar *bar = &dev->bars[0];
	u16 command = pci_read_config16(dev, PCI_COMMAND);
	u16 pmcsr = dev->pm_cap ? pci_read_config16(dev, dev->pm_cap + PCI_PMCSR) : 0;
	u64 size;

	if (pmcsr & PCI_PM_STATE_MASK) {
		pr_warn("igc: " PCI_BDF_FMT " device is not in D0 (PMCSR=%04x)\n", PCI_BDF(dev), pmcsr);
		return false;
	}
	if (command & PCI_COMMAND_MASTER) {
		pr_warn("igc: " PCI_BDF_FMT " PCI bus mastering is enabled (command=%04x)\n", PCI_BDF(dev), command);
		return false;
	}
	if (!pci_probe_mem_bar_size(dev, 0, &size) || size < IGC_RAH0 + sizeof(u32)) {
		pr_warn("igc: " PCI_BDF_FMT " cannot determine usable BAR0 size\n", PCI_BDF(dev));
		return false;
	}
	volatile void *regs = map_mmio(context, bar->address, size);

	if (!regs) {
		pr_warn("igc: " PCI_BDF_FMT " cannot map BAR0 at 0x%llx size=0x%llx\n",
			PCI_BDF(dev), bar->address, size);
		return false;
	}
	/* Firmware can assign BARs while leaving memory decoding disabled. */
	if (!pci_set_command(dev, command | PCI_COMMAND_MEMORY)) {
		pci_set_command(dev, command);
		pr_warn("igc: " PCI_BDF_FMT " cannot enable PCI memory decoding\n", PCI_BDF(dev));
		return false;
	}
	pr_info("igc: " PCI_BDF_FMT " BAR0=0x%llx size=0x%llx command=%04x PMCSR=%04x\n",
		PCI_BDF(dev), bar->address, size, pci_read_config16(dev, PCI_COMMAND), pmcsr);
	if (igc_read_identity(dev, regs))
		return true;
	pci_set_command(dev, command);
	return false;
}

void igc_probe_boot(igc_map_mmio_fn map_mmio, const void *context)
{
	const struct pci_device *dev;
	unsigned int found = 0, probed = 0;

	for (unsigned int i = 0; (dev = pci_get_device(i)); i++) {
		if (dev->vendor_id != IGC_VENDOR_INTEL || dev->device_id != IGC_DEVICE_I226_V ||
		    (dev->class_code >> 8) != IGC_CLASS_ETHERNET)
			continue;
		found++;
		if (igc_probe_one(dev, map_mmio, context))
			probed++;
	}
	if (found)
		pr_info("igc: probed %u/%u I226-V controllers\n", probed, found);
}
