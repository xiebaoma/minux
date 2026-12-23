#ifndef _MINUX_PCI_H
#define _MINUX_PCI_H

#include <minux/types.h>

#define PCI_ECAM_BUS_SHIFT 20
#define PCI_ECAM_BUS_SIZE  (1ULL << PCI_ECAM_BUS_SHIFT)
#define PCI_CONFIG_SIZE    4096U
#define PCI_MAX_BARS       6

#define PCI_COMMAND        0x04
#define PCI_COMMAND_IO     (1U << 0)
#define PCI_COMMAND_MEMORY (1U << 1)
#define PCI_COMMAND_MASTER (1U << 2)
#define PCI_COMMAND_INTX_DISABLE (1U << 10)

#define PCI_BDF_FMT "%04x:%02x:%02x.%u"
#define PCI_BDF(dev) (dev)->segment, (dev)->bus, (dev)->slot, (dev)->function

struct hw_pci_host;

/* Runtime mapping for a firmware-described host, shared by all its functions. */
struct pci_ecam {
	const struct hw_pci_host *host;
	volatile u8 *base;
};

enum pci_bar_type {
	PCI_BAR_NONE = 0,
	PCI_BAR_IO,
	PCI_BAR_MEM32,
	PCI_BAR_MEM64,
	PCI_BAR_MEM1M,
};

struct pci_bar {
	u64 address;
	enum pci_bar_type type;
	bool prefetchable;
};

struct pci_device {
	u16 segment;
	u8 bus, slot, function;
	u16 vendor_id, device_id;
	u32 class_code; /* Base class, subclass, programming interface. */
	u8 revision, header_type; /* Header type includes the multifunction bit. */
	u16 command, status;
	u16 subsystem_vendor, subsystem_device;

	struct pci_bar bars[PCI_MAX_BARS];
	u8 primary_bus, secondary_bus, subordinate_bus; /* Bridge header. */
	u8 pm_cap, msi_cap, msix_cap, pcie_cap; /* Configuration space offsets. */
	volatile u8 *config;
};

/* Scan a firmware-configured ECAM window, before interrupts and user tasks. */
int pci_scan_ecam(const struct hw_pci_host *host);
const struct pci_ecam *pci_get_ecam(unsigned int index);
const struct pci_device *pci_get_device(unsigned int index);
u16 pci_read_config16(const struct pci_device *dev, unsigned int offset);
u32 pci_read_config32(const struct pci_device *dev, unsigned int offset);
/* Write a 16-bit control register and verify its readback. */
bool pci_write_config16(const struct pci_device *dev, unsigned int offset, u16 value);
bool pci_set_command(const struct pci_device *dev, u16 command);
/* Size one assigned memory BAR on a quiescent device and restore its configuration. */
bool pci_probe_mem_bar_size(const struct pci_device *dev, unsigned int index, u64 *size);
void pci_dump(void);

#endif
