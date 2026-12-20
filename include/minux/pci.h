#ifndef _MINUX_PCI_H
#define _MINUX_PCI_H

#include <minux/types.h>

#define PCI_ECAM_BUS_SHIFT 20
#define PCI_ECAM_BUS_SIZE  (1ULL << PCI_ECAM_BUS_SHIFT)
#define PCI_CONFIG_SIZE    4096U
#define PCI_MAX_BARS       6

struct hw_pci_host;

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
	const volatile u8 *config;
};

/* Scan a firmware-configured ECAM window, before interrupts and user tasks. */
bool pci_scan_ecam(const struct hw_pci_host *host, const volatile void *window);
const struct pci_device *pci_get_device(unsigned int index);
u32 pci_read_config32(const struct pci_device *dev, unsigned int offset);
void pci_dump(void);

#endif
