#include <minux/buddy.h>
#include <minux/errno.h>
#include <minux/igc.h>
#include <minux/io.h>
#include <minux/ioremap.h>
#include <minux/irq.h>
#include <minux/page.h>
#include <minux/pci.h>
#include <minux/printk.h>
#include <minux/stddef.h>
#include <minux/string.h>
#include <minux/timer.h>

#define IGC_VENDOR_INTEL  0x8086
#define IGC_DEVICE_I226_V 0x125c
#define IGC_CLASS_ETHERNET 0x0200

#define PCI_PMCSR         4U
#define PCI_PM_STATE_MASK 3U
#define PCI_MSI_CONTROL   2U
#define PCI_MSI_ENABLE    (1U << 0)
#define PCI_MSIX_ENABLE   (1U << 15)

#define IGC_CTRL          0x0000
#define IGC_STATUS        0x0008
#define IGC_EECD          0x0010
#define IGC_CTRL_EXT      0x0018
#define IGC_MDIC          0x0020
#define IGC_RCTL          0x0100
#define IGC_TCTL          0x0400
#define IGC_PHPM          0x0e14
#define IGC_ICR           0x1500
#define IGC_IMS           0x1508
#define IGC_IMC           0x150c
#define IGC_IAM           0x1510
#define IGC_EIMS          0x1524
#define IGC_EIMC          0x1528
#define IGC_EIAC          0x152c
#define IGC_EIAM          0x1530
#define IGC_EICR          0x1580
#define IGC_RXPBS         0x2404
#define IGC_TXPBS         0x3404
#define IGC_RXCSUM        0x5000
#define IGC_RLPML         0x5004
#define IGC_RFCTL         0x5008
#define IGC_MTA           0x5200
#define IGC_RAL0          0x5400
#define IGC_RAH0          0x5404
#define IGC_MRQC          0x5818
#define IGC_MANC          0x5820
#define IGC_SWSM          0x5b50
#define IGC_SW_FW_SYNC    0x5b5c
#define IGC_UTA           0xa000

#define IGC_CTRL_GIO_MASTER_DISABLE (1U << 2)
#define IGC_CTRL_SLU      (1U << 6)
#define IGC_CTRL_FRCSPD   (1U << 11)
#define IGC_CTRL_FRCDPX   (1U << 12)
#define IGC_CTRL_RST      (1U << 26)
#define IGC_CTRL_RFCE     (1U << 27)
#define IGC_CTRL_TFCE     (1U << 28)
#define IGC_CTRL_VME      (1U << 30)
#define IGC_CTRL_PHY_RST  (1U << 31)
#define IGC_CTRL_EXT_DRV_LOAD (1U << 28)
#define IGC_EECD_AUTO_RD  (1U << 9)
#define IGC_RAH_AV        (1U << 31)
#define IGC_STATUS_FD     (1U << 0)
#define IGC_STATUS_LU     (1U << 1)
#define IGC_STATUS_SPEED_100  (1U << 6)
#define IGC_STATUS_SPEED_1000 (1U << 7)
#define IGC_STATUS_GIO_MASTER_ENABLE (1U << 19)
#define IGC_STATUS_SPEED_2500 (1U << 22)

#define IGC_RCTL_EN       (1U << 1)
#define IGC_RCTL_BAM      (1U << 15)
#define IGC_RCTL_DPF      (1U << 22)
#define IGC_RCTL_SECRC    (1U << 26)
#define IGC_RFCTL_IPV6_EX_DIS (1U << 16)
#define IGC_TCTL_EN       (1U << 1)
#define IGC_TCTL_PSP      (1U << 3)
#define IGC_TCTL_CT       (15U << 4)
#define IGC_TCTL_COLD     (63U << 12)
#define IGC_TCTL_RTLC     (1U << 24)
#define IGC_PHY_RST_COMP  (1U << 8)
#define IGC_MANC_BLOCK_PHY_RST (1U << 18)
#define IGC_SWSM_SMBI     (1U << 0)
#define IGC_SWSM_SWESMBI  (1U << 1)
#define IGC_SWFW_PHY      (1U << 1)
#define IGC_SWFW_FW_PHY   (IGC_SWFW_PHY << 16)

#define IGC_MDIC_READ     (1U << 27)
#define IGC_MDIC_WRITE    (1U << 26)
#define IGC_MDIC_READY    (1U << 28)
#define IGC_MDIC_ERROR    (1U << 30)
#define IGC_PHY_CONTROL   0
#define IGC_PHY_RESTART_AN (1U << 9)
#define IGC_PHY_ISOLATE   (1U << 10)
#define IGC_PHY_POWER_DOWN (1U << 11)
#define IGC_PHY_AN_ENABLE (1U << 12)
#define IGC_PHY_LOOPBACK  (1U << 14)
#define IGC_PHY_RESET     (1U << 15)

/* The four hardware RX and TX queues have the same register layout. */
#define IGC_HW_QUEUES     4U
#define IGC_RX_QUEUE(n)   (0xc000U + (n) * 0x40U)
#define IGC_TX_QUEUE(n)   (0xe000U + (n) * 0x40U)
#define IGC_RING_BAL      0x00
#define IGC_RING_BAH      0x04
#define IGC_RING_LEN      0x08
#define IGC_RING_SRRCTL   0x0c
#define IGC_RING_HEAD     0x10
#define IGC_RING_TAIL     0x18
#define IGC_RING_DCTL     0x28
#define IGC_RING_ENABLE   (1U << 25)
#define IGC_DCTL_PTHRESH(n) (n)
#define IGC_DCTL_HTHRESH(n) ((n) << 8)
#define IGC_DCTL_WTHRESH(n) ((n) << 16)

#define IGC_SRRCTL_BSIZEPKT(n) ((n) / 1024)
#define IGC_SRRCTL_BSIZEHDR(n) (((n) / 64) << 8)
#define IGC_SRRCTL_BSIZEPKT_MASK 0x7fU
#define IGC_SRRCTL_DESCTYPE_MASK (7U << 25)
#define IGC_SRRCTL_ADV_ONEBUF (1U << 25)
#define IGC_SRRCTL_TIMESTAMP (1U << 30)
#define IGC_SRRCTL_DROP_EN (1U << 31)

#define IGC_TXD_DATA       (3U << 20)
#define IGC_TXD_EOP        (1U << 24)
#define IGC_TXD_IFCS       (1U << 25)
#define IGC_TXD_RS         (1U << 27)
#define IGC_TXD_DEXT       (1U << 29)
#define IGC_TXD_PAYLEN_SHIFT 14
#define IGC_TXD_DD         (1U << 0)

#define IGC_RXD_DD         (1U << 0)
#define IGC_RXD_EOP        (1U << 1)
#define IGC_RXD_TSIP       (1U << 15)
#define IGC_RXD_RXE        (1U << 31)

#define IGC_ETH_HEADER_LEN 14U
#define IGC_MIN_FRAME_LEN  60U
#define IGC_FCS_LEN        4U
#define IGC_DESC_SIZE     16U
#define IGC_RING_BYTES    (IGC_RING_COUNT * IGC_DESC_SIZE)
#define IGC_BUFFER_SIZE   2048U
#define IGC_BUFFER_ORDER  5U
#define IGC_BUFFER_BYTES  (IGC_RING_COUNT * IGC_BUFFER_SIZE)

#define NS_PER_US         1000ULL
#define NS_PER_MS         1000000ULL
#define IGC_HW_TIMEOUT    (100 * NS_PER_MS)
#define IGC_MASTER_TIMEOUT (2 * NSEC_PER_SEC)
#define IGC_LINK_TIMEOUT  (3 * NSEC_PER_SEC)
#define IGC_TX_TIMEOUT    (2 * NSEC_PER_SEC)
#define IGC_MAX_POLLS     10000000U

/* Advanced descriptors, with their device-written completion layout. */
union igc_tx_desc {
	struct {
		u64 buffer_addr;
		u32 cmd_type_len, olinfo_status;
	} read;
	struct {
		u64 reserved;
		u32 nxtseq_seed, status;
	} wb;
};

union igc_rx_desc {
	struct {
		u64 packet_addr, header_addr;
	} read;
	struct {
		u32 packet_info, rss;
		u32 status_error;
		u16 length, vlan;
	} wb;
};

_Static_assert(sizeof(union igc_tx_desc) == IGC_DESC_SIZE &&
	       offsetof(union igc_tx_desc, wb.status) == 12, "igc TX descriptor layout");
_Static_assert(sizeof(union igc_rx_desc) == IGC_DESC_SIZE &&
	       offsetof(union igc_rx_desc, wb.status_error) == 8 &&
	       offsetof(union igc_rx_desc, wb.length) == 12, "igc RX descriptor layout");
_Static_assert(IGC_RING_BYTES <= PAGE_SIZE && IGC_RING_BYTES % 128 == 0,
	       "igc descriptor ring size");
_Static_assert(IGC_BUFFER_BYTES == PAGE_SIZE << IGC_BUFFER_ORDER,
	       "igc DMA buffer block size");
_Static_assert(IGC_MAX_FRAME_LEN <= IGC_BUFFER_SIZE, "igc frame buffer size");

struct igc_ring {
	struct page *descriptors;
	struct page *buffers;
	unsigned int next_to_clean, next_to_use;
};

enum igc_state {
	IGC_UNINITIALIZED,
	IGC_RUNNING,
	IGC_RECOVERING,
	IGC_FAILED,
};

struct igc_device {
	const struct pci_device *pci;
	u64 bar_size;
	volatile u8 *regs;
	u8 mac[6];
	struct igc_ring rx, tx;
	enum igc_state state;
	bool link_up, tx_link_lost, rx_discarding;
	u64 tx_progress_ns;
	struct igc_stats stats;
};

static struct igc_device nic;

static u32 igc_read32(const volatile u8 *regs, unsigned int offset)
{
	return mmio_read32((uintptr_t)regs + offset);
}

static void igc_write32(volatile u8 *regs, unsigned int offset, u32 value)
{
	mmio_write32((uintptr_t)regs + offset, value);
}

static unsigned int link_speed(u32 status)
{
	if (status & IGC_STATUS_SPEED_1000)
		return status & IGC_STATUS_SPEED_2500 ? 2500 : 1000;
	return status & IGC_STATUS_SPEED_100 ? 100 : 10;
}

static bool igc_read_identity(const struct pci_device *dev, const volatile u8 *regs, u8 *address)
{
	u32 ctrl = igc_read32(regs, IGC_CTRL);
	u32 status = igc_read32(regs, IGC_STATUS);
	u32 rah = igc_read32(regs, IGC_RAH0);
	u32 ral = igc_read32(regs, IGC_RAL0);
	u8 mac[6] = {
		(u8)ral, (u8)(ral >> 8), (u8)(ral >> 16), (u8)(ral >> 24),
		(u8)rah, (u8)(rah >> 8),
	};
	bool valid_mac = rah != ~0U && (ral || (rah & 0xffff)) && !(mac[0] & 1);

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
	if (valid_mac)
		memcpy(address, mac, sizeof(mac));
	return valid_mac;
}

static bool igc_probe_one(const struct pci_device *dev)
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
	if (!pci_probe_mem_bar_size(dev, 0, &size) ||
	    size < IGC_TX_QUEUE(IGC_HW_QUEUES - 1) + IGC_RING_DCTL + sizeof(u32)) {
		pr_warn("igc: " PCI_BDF_FMT " cannot determine usable BAR0 size\n", PCI_BDF(dev));
		return false;
	}
	volatile void *regs = ioremap(bar->address, size);

	if (!regs) {
		pr_warn("igc: " PCI_BDF_FMT " cannot map BAR0 at 0x%llx size=0x%llx\n",
			PCI_BDF(dev), bar->address, size);
		return false;
	}
	/* Firmware can assign BARs while leaving memory decoding disabled. */
	if (!pci_set_command(dev, command | PCI_COMMAND_MEMORY)) {
		iounmap(regs);
		pci_set_command(dev, command);
		pr_warn("igc: " PCI_BDF_FMT " cannot enable PCI memory decoding\n", PCI_BDF(dev));
		return false;
	}
	pr_info("igc: " PCI_BDF_FMT " BAR0=0x%llx size=0x%llx command=%04x PMCSR=%04x\n",
		PCI_BDF(dev), bar->address, size, pci_read_config16(dev, PCI_COMMAND), pmcsr);
	u8 mac[6];
	bool ok = igc_read_identity(dev, regs, mac);

	/* Select one controller in enumeration order, even if its link is down. */
	if (ok && !nic.pci) {
		nic.pci = dev;
		nic.bar_size = size;
		memcpy(nic.mac, mac, sizeof(mac));
	}
	iounmap(regs);
	if (!ok)
		pci_set_command(dev, command);
	return ok;
}

void igc_probe_boot(void)
{
	const struct pci_device *dev;
	unsigned int found = 0, probed = 0;

	for (unsigned int i = 0; (dev = pci_get_device(i)); i++) {
		if (dev->vendor_id != IGC_VENDOR_INTEL || dev->device_id != IGC_DEVICE_I226_V ||
		    (dev->class_code >> 8) != IGC_CLASS_ETHERNET)
			continue;
		found++;
		if (igc_probe_one(dev))
			probed++;
	}
	if (found)
		pr_info("igc: probed %u/%u I226-V controllers\n", probed, found);
}

/* The platform starts HPET before entering the active initialization path. */
static bool igc_wait32(struct igc_device *dev, unsigned int reg, u32 mask,
		       u32 expected, u64 timeout_ns, const char *operation)
{
	u64 start = monotonic_time_ns();
	u32 value = ~0U;

	/* The poll limit also bounds the wait if the clock fails to advance. */
	for (unsigned int i = 0; i < IGC_MAX_POLLS; i++) {
		value = igc_read32(dev->regs, reg);
		if (value != ~0U && (value & mask) == expected)
			return true;
		if (monotonic_time_ns() - start >= timeout_ns)
			break;
	}
	pr_warn("igc: " PCI_BDF_FMT " %s timeout reg=%04x value=%08x mask=%08x expected=%08x\n",
		PCI_BDF(dev->pci), operation, reg, value, mask, expected);
	return false;
}

static bool igc_delay(struct igc_device *dev, u64 ns)
{
	u64 start = monotonic_time_ns();

	for (unsigned int i = 0; i < IGC_MAX_POLLS; i++)
		if (monotonic_time_ns() - start >= ns)
			return true;
	pr_warn("igc: " PCI_BDF_FMT " hardware delay did not complete (%llu ns)\n",
		PCI_BDF(dev->pci), ns);
	return false;
}

static bool igc_mask_interrupts(struct igc_device *dev)
{
	volatile u8 *regs = dev->regs;

	igc_write32(regs, IGC_IMC, ~0U);
	igc_write32(regs, IGC_EIMC, ~0U);
	igc_write32(regs, IGC_IAM, 0);
	igc_write32(regs, IGC_EIAM, 0);
	igc_write32(regs, IGC_EIAC, 0);
	/* Reading back a register drains the posted PCIe writes. */
	u32 ims = igc_read32(regs, IGC_IMS);
	u32 eims = igc_read32(regs, IGC_EIMS);

	(void)igc_read32(regs, IGC_ICR);
	(void)igc_read32(regs, IGC_EICR);
	if (ims || eims) {
		pr_warn("igc: " PCI_BDF_FMT " cannot mask interrupts (IMS=%08x EIMS=%08x)\n",
			PCI_BDF(dev->pci), ims, eims);
		return false;
	}
	return true;
}

static bool igc_disable_pci_interrupts(const struct pci_device *dev, u16 command)
{
	if (!pci_set_command(dev, command | PCI_COMMAND_INTX_DISABLE))
		return false;
	if (dev->msi_cap) {
		unsigned int offset = dev->msi_cap + PCI_MSI_CONTROL;
		u16 control = pci_read_config16(dev, offset);

		if (control == (u16)~0U ||
		    ((control & PCI_MSI_ENABLE) &&
		     !pci_write_config16(dev, offset, control & ~PCI_MSI_ENABLE)))
			return false;
	}
	if (dev->msix_cap) {
		unsigned int offset = dev->msix_cap + PCI_MSI_CONTROL;
		u16 control = pci_read_config16(dev, offset);

		if (control == (u16)~0U ||
		    ((control & PCI_MSIX_ENABLE) &&
		     !pci_write_config16(dev, offset, control & ~PCI_MSIX_ENABLE)))
			return false;
	}
	return true;
}

static bool igc_disable_master(struct igc_device *dev)
{
	u32 ctrl = igc_read32(dev->regs, IGC_CTRL);

	if (ctrl == ~0U) {
		pr_warn("igc: " PCI_BDF_FMT " cannot access CTRL for master disable\n",
			PCI_BDF(dev->pci));
		return false;
	}
	igc_write32(dev->regs, IGC_CTRL, ctrl | IGC_CTRL_GIO_MASTER_DISABLE);
	return igc_wait32(dev, IGC_STATUS, IGC_STATUS_GIO_MASTER_ENABLE, 0,
			  IGC_MASTER_TIMEOUT, "PCIe master disable");
}

static bool igc_reset(struct igc_device *dev)
{
	volatile u8 *regs = dev->regs;

	if (!igc_mask_interrupts(dev) || !igc_disable_master(dev))
		return false;
	/* A runtime reset may have live queues. Keep PCI bus mastering disabled
	 * until the rings have been rebuilt, even if MAC reset clears the GIO bit.
	 */
	u16 command = pci_read_config16(dev->pci, PCI_COMMAND);

	if (command == (u16)~0U || !(command & PCI_COMMAND_MEMORY) ||
	    ((command & PCI_COMMAND_MASTER) &&
	     !pci_set_command(dev->pci, command & ~PCI_COMMAND_MASTER))) {
		pr_warn("igc: " PCI_BDF_FMT " cannot disable PCI bus mastering for reset\n",
			PCI_BDF(dev->pci));
		return false;
	}
	igc_write32(regs, IGC_RCTL, 0);
	igc_write32(regs, IGC_TCTL, IGC_TCTL_PSP);
	(void)igc_read32(regs, IGC_STATUS);
	if (!igc_delay(dev, 10 * NS_PER_MS))
		return false;

	u32 ctrl = igc_read32(regs, IGC_CTRL);

	if (ctrl == ~0U)
		return false;
	igc_write32(regs, IGC_CTRL, ctrl | IGC_CTRL_RST);
	(void)igc_read32(regs, IGC_STATUS);
	if (!igc_delay(dev, NS_PER_MS) ||
	    !igc_wait32(dev, IGC_CTRL, IGC_CTRL_RST, 0, IGC_HW_TIMEOUT, "MAC reset") ||
	    !igc_wait32(dev, IGC_EECD, IGC_EECD_AUTO_RD, IGC_EECD_AUTO_RD,
			IGC_HW_TIMEOUT, "NVM auto-read") || !igc_mask_interrupts(dev))
		return false;
	igc_write32(regs, IGC_RCTL, 0);
	igc_write32(regs, IGC_TCTL, IGC_TCTL_PSP);
	pr_info("igc: " PCI_BDF_FMT " reset complete CTRL=%08x STATUS=%08x EECD=%08x\n",
		PCI_BDF(dev->pci), igc_read32(regs, IGC_CTRL), igc_read32(regs, IGC_STATUS),
		igc_read32(regs, IGC_EECD));
	return true;
}

static bool igc_disable_queues(struct igc_device *dev)
{
	volatile u8 *regs = dev->regs;

	/* Gate all descriptor fetches after MAC and PHY initialization. */
	igc_write32(regs, IGC_RCTL, 0);
	igc_write32(regs, IGC_TCTL, IGC_TCTL_PSP);
	for (unsigned int i = 0; i < IGC_HW_QUEUES; i++) {
		igc_write32(regs, IGC_RX_QUEUE(i) + IGC_RING_DCTL, 0);
		igc_write32(regs, IGC_TX_QUEUE(i) + IGC_RING_DCTL, 0);
		if (!igc_wait32(dev, IGC_RX_QUEUE(i) + IGC_RING_DCTL, IGC_RING_ENABLE, 0,
				IGC_HW_TIMEOUT, "RX queue disable") ||
		    !igc_wait32(dev, IGC_TX_QUEUE(i) + IGC_RING_DCTL, IGC_RING_ENABLE, 0,
				IGC_HW_TIMEOUT, "TX queue disable"))
			return false;
	}
	return igc_wait32(dev, IGC_RCTL, IGC_RCTL_EN, 0, IGC_HW_TIMEOUT, "RX disable") &&
	       igc_wait32(dev, IGC_TCTL, IGC_TCTL_EN, 0, IGC_HW_TIMEOUT, "TX disable");
}

static bool igc_restore_mac(struct igc_device *dev)
{
	const u8 *mac = dev->mac;
	u32 low = (u32)mac[0] | (u32)mac[1] << 8 | (u32)mac[2] << 16 | (u32)mac[3] << 24;
	u32 high = (u32)mac[4] | (u32)mac[5] << 8 | IGC_RAH_AV;

	igc_write32(dev->regs, IGC_RAL0, low);
	(void)igc_read32(dev->regs, IGC_STATUS);
	igc_write32(dev->regs, IGC_RAH0, high);
	if (igc_read32(dev->regs, IGC_RAL0) != low || igc_read32(dev->regs, IGC_RAH0) != high) {
		pr_warn("igc: " PCI_BDF_FMT " cannot restore RAR0\n", PCI_BDF(dev->pci));
		return false;
	}
	return true;
}

static void igc_release_hw_semaphore(struct igc_device *dev)
{
	u32 swsm = igc_read32(dev->regs, IGC_SWSM);

	if (swsm != ~0U) {
		igc_write32(dev->regs, IGC_SWSM, swsm & ~(IGC_SWSM_SMBI | IGC_SWSM_SWESMBI));
		(void)igc_read32(dev->regs, IGC_STATUS);
	}
}

static bool igc_acquire_hw_semaphore(struct igc_device *dev)
{
	/* Reading an available SMBI bit acquires the software semaphore. */
	if (!igc_wait32(dev, IGC_SWSM, IGC_SWSM_SMBI, 0, IGC_HW_TIMEOUT,
			"software semaphore"))
		return false;
	u32 swsm = ~0U;

	for (unsigned int i = 0; i < 200; i++) {
		swsm = igc_read32(dev->regs, IGC_SWSM);
		if (swsm == ~0U)
			break;
		igc_write32(dev->regs, IGC_SWSM, swsm | IGC_SWSM_SWESMBI);
		swsm = igc_read32(dev->regs, IGC_SWSM);
		if (swsm != ~0U && (swsm & IGC_SWSM_SWESMBI))
			return true;
		if (!igc_delay(dev, 500 * NS_PER_US))
			break;
	}
	igc_release_hw_semaphore(dev);
	pr_warn("igc: " PCI_BDF_FMT " firmware semaphore timeout (SWSM=%08x)\n",
		PCI_BDF(dev->pci), swsm);
	return false;
}

static bool igc_acquire_phy(struct igc_device *dev)
{
	u32 sync = ~0U;

	for (unsigned int i = 0; i < 200; i++) {
		if (!igc_acquire_hw_semaphore(dev))
			return false;
		sync = igc_read32(dev->regs, IGC_SW_FW_SYNC);
		bool available = sync != ~0U && !(sync & (IGC_SWFW_PHY | IGC_SWFW_FW_PHY));

		if (available) {
			igc_write32(dev->regs, IGC_SW_FW_SYNC, sync | IGC_SWFW_PHY);
			sync = igc_read32(dev->regs, IGC_SW_FW_SYNC);
		}
		igc_release_hw_semaphore(dev);
		if (available) {
			if (sync != ~0U && (sync & IGC_SWFW_PHY))
				return true;
			break;
		}
		if (sync == ~0U || !igc_delay(dev, 5 * NS_PER_MS))
			break;
	}
	pr_warn("igc: " PCI_BDF_FMT " cannot acquire PHY ownership (SW_FW_SYNC=%08x)\n",
		PCI_BDF(dev->pci), sync);
	return false;
}

static bool igc_release_phy(struct igc_device *dev)
{
	if (!igc_acquire_hw_semaphore(dev))
		return false;
	u32 sync = igc_read32(dev->regs, IGC_SW_FW_SYNC);

	if (sync != ~0U) {
		igc_write32(dev->regs, IGC_SW_FW_SYNC, sync & ~IGC_SWFW_PHY);
		sync = igc_read32(dev->regs, IGC_SW_FW_SYNC);
	}
	igc_release_hw_semaphore(dev);
	if (sync & IGC_SWFW_PHY) {
		pr_warn("igc: " PCI_BDF_FMT " cannot release PHY ownership (SW_FW_SYNC=%08x)\n",
			PCI_BDF(dev->pci), sync);
		return false;
	}
	return true;
}

static bool igc_reset_phy(struct igc_device *dev)
{
	u32 ctrl = igc_read32(dev->regs, IGC_CTRL);

	if (ctrl == ~0U)
		return false;
	igc_write32(dev->regs, IGC_CTRL, ctrl | IGC_CTRL_PHY_RST);
	(void)igc_read32(dev->regs, IGC_STATUS);
	bool held = igc_delay(dev, 100 * NS_PER_US);

	igc_write32(dev->regs, IGC_CTRL, ctrl & ~IGC_CTRL_PHY_RST);
	(void)igc_read32(dev->regs, IGC_STATUS);
	return held && igc_delay(dev, 150 * NS_PER_US) &&
	       igc_wait32(dev, IGC_PHPM, IGC_PHY_RST_COMP, IGC_PHY_RST_COMP,
			  IGC_HW_TIMEOUT, "PHY reset");
}

/* I226's integrated PHY uses address zero. The caller holds PHY ownership. */
static bool igc_mdio(struct igc_device *dev, u32 command, u16 *result)
{
	igc_write32(dev->regs, IGC_MDIC, command);
	if (!igc_wait32(dev, IGC_MDIC, IGC_MDIC_READY, IGC_MDIC_READY,
			IGC_HW_TIMEOUT, "MDIO transaction"))
		return false;
	u32 mdic = igc_read32(dev->regs, IGC_MDIC);

	if (!(mdic & IGC_MDIC_READY) || (mdic & IGC_MDIC_ERROR)) {
		pr_warn("igc: " PCI_BDF_FMT " MDIO error (MDIC=%08x)\n", PCI_BDF(dev->pci), mdic);
		return false;
	}
	if (result)
		*result = (u16)mdic;
	return true;
}

static bool igc_restart_autoneg(struct igc_device *dev)
{
	u16 control;

	if (!igc_mdio(dev, IGC_MDIC_READ | (IGC_PHY_CONTROL << 16), &control))
		return false;
	if (control == (u16)~0U) {
		pr_warn("igc: " PCI_BDF_FMT " invalid PHY control register\n", PCI_BDF(dev->pci));
		return false;
	}
	/* Retain the PHY's default advertisement and enable copper auto-negotiation. */
	control &= ~(IGC_PHY_POWER_DOWN | IGC_PHY_ISOLATE | IGC_PHY_LOOPBACK | IGC_PHY_RESET);
	control |= IGC_PHY_AN_ENABLE | IGC_PHY_RESTART_AN;
	if (!igc_mdio(dev, IGC_MDIC_WRITE | (IGC_PHY_CONTROL << 16) | control, NULL))
		return false;
	pr_info("igc: " PCI_BDF_FMT " PHY auto-negotiation started (BMCR=%04x)\n",
		PCI_BDF(dev->pci), control);
	return true;
}

static bool igc_set_mac_autoneg(struct igc_device *dev)
{
	u32 ctrl = igc_read32(dev->regs, IGC_CTRL);

	if (ctrl == ~0U)
		return false;
	ctrl |= IGC_CTRL_SLU;
	ctrl &= ~(IGC_CTRL_FRCSPD | IGC_CTRL_FRCDPX);
	igc_write32(dev->regs, IGC_CTRL, ctrl);
	return true;
}

static bool igc_setup_link(struct igc_device *dev)
{
	u32 manc = igc_read32(dev->regs, IGC_MANC);

	if (manc == ~0U)
		return false;
	if (manc & IGC_MANC_BLOCK_PHY_RST) {
		pr_info("igc: " PCI_BDF_FMT " PHY reset controlled by firmware\n", PCI_BDF(dev->pci));
	} else {
		if (!igc_set_mac_autoneg(dev) || !igc_acquire_phy(dev))
			return false;
		bool ok = igc_reset_phy(dev) && igc_restart_autoneg(dev);
		bool released = igc_release_phy(dev);

		if (!ok || !released)
			return false;
	}
	/* A disconnected cable is valid. Negotiation can finish after boot. */
	igc_wait32(dev, IGC_STATUS, IGC_STATUS_LU, IGC_STATUS_LU,
		   IGC_LINK_TIMEOUT, "link auto-negotiation");
	return true;
}

static bool igc_alloc_ring(struct igc_ring *ring)
{
	ring->descriptors = alloc_pages(0);
	if (!ring->descriptors)
		return false;
	ring->buffers = alloc_pages(IGC_BUFFER_ORDER);
	if (!ring->buffers)
		return false;
	memset(page_address(ring->descriptors), 0, PAGE_SIZE);
	memset(page_address(ring->buffers), 0, IGC_BUFFER_BYTES);
	return true;
}

static void igc_free_ring(struct igc_ring *ring)
{
	if (ring->buffers)
		free_pages(ring->buffers, IGC_BUFFER_ORDER);
	if (ring->descriptors)
		free_pages(ring->descriptors, 0);
	*ring = (struct igc_ring){0};
}

/* Stage queue 0's DMA address and length with its engine and fetching disabled. */
static bool igc_program_ring(struct igc_device *dev, const struct igc_ring *ring,
			     unsigned int base, const char *name)
{
	u64 address = page_to_phys(ring->descriptors);
	u64 buffers = page_to_phys(ring->buffers);
	volatile u8 *regs = dev->regs;

	igc_write32(regs, base + IGC_RING_BAL, (u32)address);
	igc_write32(regs, base + IGC_RING_BAH, (u32)(address >> 32));
	igc_write32(regs, base + IGC_RING_LEN, IGC_RING_BYTES);
	igc_write32(regs, base + IGC_RING_HEAD, 0);
	igc_write32(regs, base + IGC_RING_TAIL, 0);

	u32 low = igc_read32(regs, base + IGC_RING_BAL);
	u32 high = igc_read32(regs, base + IGC_RING_BAH);
	u32 length = igc_read32(regs, base + IGC_RING_LEN);
	u32 head = igc_read32(regs, base + IGC_RING_HEAD);
	u32 tail = igc_read32(regs, base + IGC_RING_TAIL);

	if ((((u64)high << 32) | low) != address || length != IGC_RING_BYTES || head || tail) {
		pr_warn("igc: " PCI_BDF_FMT " %s ring readback failed (base=%08x%08x len=%u head=%u tail=%u)\n",
			PCI_BDF(dev->pci), name, high, low, length, head, tail);
		return false;
	}
	pr_info("igc: " PCI_BDF_FMT " %s DMA descriptors=0x%016llx buffers=0x%016llx count=%u buffer-size=%u\n",
		PCI_BDF(dev->pci), name, address, buffers, IGC_RING_COUNT, IGC_BUFFER_SIZE);
	return true;
}

static void igc_post_rx_desc(struct igc_device *dev, unsigned int slot)
{
	volatile union igc_rx_desc *desc = page_address(dev->rx.descriptors);
	u64 address = page_to_phys(dev->rx.buffers) + (u64)slot * IGC_BUFFER_SIZE;

	/* Writeback overlays both address fields. Restore the packet address
	 * and clear the entire second qword (including DD) for each reuse.
	 */
	desc[slot].read.packet_addr = cpu_to_le64(address);
	desc[slot].read.header_addr = 0;
}

/* The engines and PCI bus mastering must be disabled before rebuilding rings. */
static bool igc_prepare_queues(struct igc_device *dev)
{
	volatile u8 *regs = dev->regs;
	u32 ctrl = igc_read32(regs, IGC_CTRL);

	if (ctrl == ~0U)
		return false;
	/* Standard packet buffers from the I225/I226 initialization sequence.
	 * RX has 34 KiB plus 2 KiB for management; TX queue 0 has 20 KiB
	 * plus 4 KiB for management.
	 */
	igc_write32(regs, IGC_RXPBS, 34U | (2U << 6));
	igc_write32(regs, IGC_TXPBS, 20U | (4U << 24));
	igc_write32(regs, IGC_CTRL, ctrl & ~(IGC_CTRL_VME | IGC_CTRL_RFCE | IGC_CTRL_TFCE));
	igc_write32(regs, IGC_MRQC, 0); /* Default receive queue 0, RSS off. */
	igc_write32(regs, IGC_RXCSUM, 0);
	igc_write32(regs, IGC_RFCTL, IGC_RFCTL_IPV6_EX_DIS);
	igc_write32(regs, IGC_RLPML, IGC_MAX_FRAME_LEN + IGC_FCS_LEN);

	/* RAR0 is the station address. Clear additional host address filters. */
	for (unsigned int i = 1; i < 16; i++) {
		igc_write32(regs, IGC_RAH0 + i * 8, 0);
		igc_write32(regs, IGC_RAL0 + i * 8, 0);
	}
	for (unsigned int i = 0; i < 128; i++) {
		igc_write32(regs, IGC_MTA + i * 4, 0);
		igc_write32(regs, IGC_UTA + i * 4, 0);
	}

	memset(page_address(dev->tx.descriptors), 0, IGC_RING_BYTES);
	for (unsigned int i = 0; i < IGC_RING_COUNT; i++)
		igc_post_rx_desc(dev, i);
	dev->tx.next_to_clean = dev->tx.next_to_use = 0;
	dev->rx.next_to_clean = 0;
	/* RDT is exclusive. All slots are prepared; the initial tail leaves
	 * one descriptor in reserve to distinguish an empty hardware queue.
	 */
	dev->rx.next_to_use = IGC_RING_COUNT - 1;
	dev->rx_discarding = false;
	dev->tx_link_lost = false;
	dev->tx_progress_ns = 0;

	if (!igc_program_ring(dev, &dev->rx, IGC_RX_QUEUE(0), "RX") ||
	    !igc_program_ring(dev, &dev->tx, IGC_TX_QUEUE(0), "TX"))
		return false;

	u32 srrctl = IGC_SRRCTL_BSIZEPKT(IGC_BUFFER_SIZE) | IGC_SRRCTL_BSIZEHDR(256U) |
		     IGC_SRRCTL_ADV_ONEBUF | IGC_SRRCTL_DROP_EN;

	igc_write32(regs, IGC_RX_QUEUE(0) + IGC_RING_SRRCTL, srrctl);
	u32 actual = igc_read32(regs, IGC_RX_QUEUE(0) + IGC_RING_SRRCTL);
	u32 mask = IGC_SRRCTL_BSIZEPKT_MASK | IGC_SRRCTL_DESCTYPE_MASK |
		   IGC_SRRCTL_TIMESTAMP | IGC_SRRCTL_DROP_EN;

	if ((actual & mask) != (srrctl & mask)) {
		pr_warn("igc: " PCI_BDF_FMT " SRRCTL readback failed (%08x expected %08x)\n",
			PCI_BDF(dev->pci), actual, srrctl);
		return false;
	}
	return true;
}

static bool igc_enable_master(struct igc_device *dev, u16 command, u32 ctrl_ext)
{
	u32 ctrl = igc_read32(dev->regs, IGC_CTRL);

	if (ctrl == ~0U || ctrl_ext == ~0U || pci_read_config16(dev->pci, PCI_COMMAND) != command) {
		pr_warn("igc: " PCI_BDF_FMT " unexpected state before bus mastering\n", PCI_BDF(dev->pci));
		return false;
	}
	igc_write32(dev->regs, IGC_CTRL_EXT, ctrl_ext | IGC_CTRL_EXT_DRV_LOAD);
	igc_write32(dev->regs, IGC_CTRL, ctrl & ~IGC_CTRL_GIO_MASTER_DISABLE);
	if (!igc_wait32(dev, IGC_CTRL, IGC_CTRL_GIO_MASTER_DISABLE, 0,
			IGC_HW_TIMEOUT, "PCIe master enable"))
		return false;
	/* Complete descriptor and buffer stores before allowing DMA. */
	io_barrier();
	if (!pci_set_command(dev->pci, command | PCI_COMMAND_MASTER)) {
		pr_warn("igc: " PCI_BDF_FMT " cannot enable PCI bus mastering\n", PCI_BDF(dev->pci));
		return false;
	}
	return true;
}

static bool igc_start_queues(struct igc_device *dev)
{
	volatile u8 *regs = dev->regs;
	unsigned int rx_base = IGC_RX_QUEUE(0), tx_base = IGC_TX_QUEUE(0);

	igc_write32(regs, IGC_TCTL, IGC_TCTL_EN | IGC_TCTL_PSP | IGC_TCTL_CT |
		    IGC_TCTL_COLD | IGC_TCTL_RTLC);
	igc_write32(regs, IGC_RCTL, IGC_RCTL_EN | IGC_RCTL_BAM | IGC_RCTL_DPF | IGC_RCTL_SECRC);
	/* Single-packet polling: TX requests status on every descriptor
	 * with WTHRESH=0, and RX has a one-descriptor writeback threshold.
	 */
	igc_write32(regs, tx_base + IGC_RING_DCTL,
		    IGC_RING_ENABLE | IGC_DCTL_PTHRESH(8U) | IGC_DCTL_HTHRESH(1U));
	igc_write32(regs, rx_base + IGC_RING_DCTL,
		    IGC_RING_ENABLE | IGC_DCTL_PTHRESH(8U) | IGC_DCTL_HTHRESH(1U) |
		    IGC_DCTL_WTHRESH(1U));
	if (!igc_wait32(dev, IGC_TCTL, IGC_TCTL_EN, IGC_TCTL_EN, IGC_HW_TIMEOUT, "TX enable") ||
	    !igc_wait32(dev, IGC_RCTL, IGC_RCTL_EN, IGC_RCTL_EN, IGC_HW_TIMEOUT, "RX enable") ||
	    !igc_wait32(dev, tx_base + IGC_RING_DCTL, IGC_RING_ENABLE, IGC_RING_ENABLE,
			IGC_HW_TIMEOUT, "TX queue enable") ||
	    !igc_wait32(dev, rx_base + IGC_RING_DCTL, IGC_RING_ENABLE, IGC_RING_ENABLE,
			IGC_HW_TIMEOUT, "RX queue enable"))
		return false;
	io_barrier();
	igc_write32(regs, rx_base + IGC_RING_TAIL, dev->rx.next_to_use);
	if (igc_read32(regs, rx_base + IGC_RING_TAIL) != dev->rx.next_to_use) {
		pr_warn("igc: " PCI_BDF_FMT " RX tail readback failed\n", PCI_BDF(dev->pci));
		return false;
	}
	pr_info("igc: " PCI_BDF_FMT " polling queues ready PCI Command=%04x RXDCTL0=%08x TXDCTL0=%08x RDT=%u\n",
		PCI_BDF(dev->pci), pci_read_config16(dev->pci, PCI_COMMAND),
		igc_read32(regs, rx_base + IGC_RING_DCTL), igc_read32(regs, tx_base + IGC_RING_DCTL),
		dev->rx.next_to_use);
	return true;
}

void igc_init_boot(bool direct_dma)
{
	struct igc_device *dev = &nic;

	if (!dev->pci || dev->regs)
		return;
	if (!direct_dma) {
		pr_warn("igc: " PCI_BDF_FMT " direct DMA unavailable (remapping enabled or unverified)\n",
			PCI_BDF(dev->pci));
		dev->state = IGC_FAILED;
		return;
	}
	u16 command = pci_read_config16(dev->pci, PCI_COMMAND);

	if (command == (u16)~0U || (command & PCI_COMMAND_MASTER) ||
	    !(command & PCI_COMMAND_MEMORY)) {
		pr_warn("igc: " PCI_BDF_FMT " unexpected PCI Command=%04x\n", PCI_BDF(dev->pci), command);
		dev->state = IGC_FAILED;
		return;
	}
	dev->regs = ioremap(dev->pci->bars[0].address, dev->bar_size);
	if (!dev->regs) {
		pr_warn("igc: " PCI_BDF_FMT " cannot retain BAR0 mapping\n", PCI_BDF(dev->pci));
		dev->state = IGC_FAILED;
		return;
	}
	pr_info("igc: " PCI_BDF_FMT " initializing controller for polling DMA\n", PCI_BDF(dev->pci));

	command |= PCI_COMMAND_INTX_DISABLE;
	bool master_attempted = false;
	bool driver_loaded = false;
	u32 ctrl_ext = 0;

	if (!igc_disable_pci_interrupts(dev->pci, command)) {
		pr_warn("igc: " PCI_BDF_FMT " cannot disable PCI interrupts\n", PCI_BDF(dev->pci));
		goto fail;
	}
	if (!igc_reset(dev))
		goto fail;
	if (pci_read_config16(dev->pci, PCI_COMMAND) != command) {
		pr_warn("igc: " PCI_BDF_FMT " PCI Command changed during reset\n", PCI_BDF(dev->pci));
		goto fail;
	}
	if (!igc_setup_link(dev) || !igc_restore_mac(dev) ||
	    !igc_read_identity(dev->pci, dev->regs, dev->mac) ||
	    !igc_disable_queues(dev) || !igc_mask_interrupts(dev))
		goto fail;
	if (!igc_alloc_ring(&dev->rx) || !igc_alloc_ring(&dev->tx)) {
		pr_warn("igc: " PCI_BDF_FMT " cannot allocate DMA rings and buffers\n", PCI_BDF(dev->pci));
		goto fail;
	}
	if (!igc_prepare_queues(dev))
		goto fail;

	ctrl_ext = igc_read32(dev->regs, IGC_CTRL_EXT);
	if (ctrl_ext == ~0U)
		goto fail;
	driver_loaded = true;
	master_attempted = true;
	if (!igc_enable_master(dev, command, ctrl_ext) || !igc_start_queues(dev))
		goto fail;
	u32 status = igc_read32(dev->regs, IGC_STATUS);

	if (status == ~0U)
		goto fail;
	dev->link_up = (status & IGC_STATUS_LU) != 0;
	dev->state = IGC_RUNNING;
	return;

fail:
	dev->state = IGC_FAILED;
	pr_warn("igc: " PCI_BDF_FMT " controller initialization failed\n", PCI_BDF(dev->pci));
	/* Once master enable was attempted, retain DMA memory unless the device
	 * has stopped issuing requests and PCI Command is confirmed disabled.
	 */
	u16 current = pci_read_config16(dev->pci, PCI_COMMAND);
	bool idle = !(master_attempted || (current & PCI_COMMAND_MASTER)) || igc_disable_master(dev);

	pci_set_command(dev->pci, command);
	current = pci_read_config16(dev->pci, PCI_COMMAND);
	/* Preserve the register and descriptor evidence before releasing the rings. */
	igc_dump_state();

	if ((!idle || (current & PCI_COMMAND_MASTER)) && (dev->tx.descriptors || dev->rx.descriptors)) {
		pr_warn("igc: " PCI_BDF_FMT " retaining DMA memory (master stop unconfirmed)\n",
			PCI_BDF(dev->pci));
		return;
	}
	if (master_attempted)
		igc_disable_queues(dev);
	if (driver_loaded)
		igc_write32(dev->regs, IGC_CTRL_EXT, ctrl_ext);
	igc_free_ring(&dev->tx);
	igc_free_ring(&dev->rx);
	iounmap(dev->regs);
	dev->regs = NULL;
}

static unsigned int igc_next_slot(unsigned int slot)
{
	return (slot + 1) % IGC_RING_COUNT;
}

static unsigned int igc_tx_pending(const struct igc_device *dev)
{
	return (dev->tx.next_to_use + IGC_RING_COUNT - dev->tx.next_to_clean) % IGC_RING_COUNT;
}

static int igc_state_error(const struct igc_device *dev)
{
	switch (dev->state) {
	case IGC_RUNNING:
		return 0;
	case IGC_RECOVERING:
		return -EAGAIN;
	case IGC_FAILED:
		return -EIO;
	case IGC_UNINITIALIZED:
		return -ENODEV;
	}
	return -EIO;
}

/* All paths stop using the rings on failure. Keep their pages pinned,
 * since device-side DMA completion may no longer be observable.
 */
static void igc_runtime_failure(struct igc_device *dev, const char *reason)
{
	if (dev->state == IGC_RUNNING)
		dev->stats.tx_aborted += igc_tx_pending(dev);
	dev->state = IGC_FAILED;
	dev->link_up = false;

	u16 command = pci_read_config16(dev->pci, PCI_COMMAND);

	if (command != (u16)~0U && (command & PCI_COMMAND_MASTER))
		pci_set_command(dev->pci, command & ~PCI_COMMAND_MASTER);
	pr_warn("igc: " PCI_BDF_FMT " %s, DMA memory retained (command=%04x)\n",
		PCI_BDF(dev->pci), reason, pci_read_config16(dev->pci, PCI_COMMAND));
}

/* The caller serializes access with the other ring operations. */
static int igc_update_link(struct igc_device *dev)
{
	u32 status = igc_read32(dev->regs, IGC_STATUS);

	if (status == ~0U) {
		igc_runtime_failure(dev, "STATUS inaccessible");
		return -EIO;
	}
	bool up = (status & IGC_STATUS_LU) != 0;

	if (!up && igc_tx_pending(dev))
		dev->tx_link_lost = true;
	if (up != dev->link_up) {
		if (up)
			pr_info("igc: " PCI_BDF_FMT " link=up speed=%uMb/s duplex=%s\n",
				PCI_BDF(dev->pci), link_speed(status), status & IGC_STATUS_FD ? "full" : "half");
		else
			pr_info("igc: " PCI_BDF_FMT " link=down\n", PCI_BDF(dev->pci));
		dev->link_up = up;
	}
	return up;
}

int igc_get_mac(u8 mac[6])
{
	if (!mac)
		return -EINVAL;
	unsigned long flags = arch_local_irq_save();
	int err = igc_state_error(&nic);

	if (!err)
		memcpy(mac, nic.mac, sizeof(nic.mac));
	arch_local_irq_restore(flags);
	return err;
}

int igc_link_status(void)
{
	unsigned long flags = arch_local_irq_save();
	int ret = igc_state_error(&nic);

	if (!ret)
		ret = igc_update_link(&nic);
	arch_local_irq_restore(flags);
	return ret;
}

/* Caller owns the TX ring until the tail doorbell publishes the descriptor. */
static int igc_submit_frame(struct igc_device *dev, const void *frame, size_t len)
{
	unsigned int slot = dev->tx.next_to_use;
	unsigned int next = igc_next_slot(slot);

	if (next == dev->tx.next_to_clean) {
		dev->stats.tx_full++;
		return -EAGAIN;
	}
	u8 *buffer = (u8 *)page_address(dev->tx.buffers) + (size_t)slot * IGC_BUFFER_SIZE;

	memcpy(buffer, frame, len);
	if (len < IGC_MIN_FRAME_LEN) {
		memset(buffer + len, 0, IGC_MIN_FRAME_LEN - len);
		len = IGC_MIN_FRAME_LEN;
	}
	volatile union igc_tx_desc *desc = page_address(dev->tx.descriptors);
	u64 address = page_to_phys(dev->tx.buffers) + (u64)slot * IGC_BUFFER_SIZE;
	u32 command = IGC_TXD_DATA | IGC_TXD_DEXT | IGC_TXD_EOP | IGC_TXD_IFCS | IGC_TXD_RS;

	desc[slot].read.buffer_addr = cpu_to_le64(address);
	desc[slot].read.cmd_type_len = cpu_to_le32(command | (u32)len);
	desc[slot].read.olinfo_status = cpu_to_le32((u32)len << IGC_TXD_PAYLEN_SHIFT);
	if (slot == dev->tx.next_to_clean)
		dev->tx_progress_ns = monotonic_time_ns();
	dev->tx.next_to_use = next;
	dev->stats.tx_submitted++;
	io_barrier();
	igc_write32(dev->regs, IGC_TX_QUEUE(0) + IGC_RING_TAIL, next);
	return 0;
}

int igc_tx_submit(const void *frame, size_t len)
{
	if (!frame)
		return -EINVAL;
	if (len < IGC_ETH_HEADER_LEN || len > IGC_MAX_FRAME_LEN)
		return -EMSGSIZE;
	unsigned long flags = arch_local_irq_save();
	int err = igc_state_error(&nic);

	if (!err) {
		int link = igc_update_link(&nic);

		if (link < 0)
			err = link;
		else if (!link)
			err = -ENETDOWN;
		else if (nic.tx_link_lost)
			err = -EAGAIN;
		else
			err = igc_submit_frame(&nic, frame, len);
	}
	arch_local_irq_restore(flags);
	return err;
}

static int igc_reclaim_tx(struct igc_device *dev)
{
	volatile union igc_tx_desc *desc = page_address(dev->tx.descriptors);
	int completed = 0;

	while (dev->tx.next_to_clean != dev->tx.next_to_use) {
		unsigned int slot = dev->tx.next_to_clean;

		if (!(le32_to_cpu(desc[slot].wb.status) & IGC_TXD_DD))
			break;
		/* The device has finished accessing this descriptor and buffer. */
		io_barrier();
		desc[slot].wb.status = 0;
		dev->tx.next_to_clean = igc_next_slot(slot);
		completed++;
	}
	if (completed) {
		dev->stats.tx_completed += completed;
		dev->tx_progress_ns = monotonic_time_ns();
	}
	if (!igc_tx_pending(dev))
		dev->tx_link_lost = false;
	return completed;
}

/* Called after stopping DMA when recovery is about to replace the RX ring. */
static void igc_discard_rx(struct igc_device *dev)
{
	volatile union igc_rx_desc *desc = page_address(dev->rx.descriptors);
	unsigned int slot = dev->rx.next_to_clean;
	bool partial = dev->rx_discarding;

	while (slot != dev->rx.next_to_use) {
		u32 status = le32_to_cpu(desc[slot].wb.status_error);

		if (!(status & IGC_RXD_DD))
			break;
		if (status & IGC_RXD_EOP)
			dev->stats.rx_dropped++;
		partial = !(status & IGC_RXD_EOP);
		slot = igc_next_slot(slot);
	}
	if (partial)
		dev->stats.rx_dropped++;
}

/* A link loss can leave TX descriptors with no future DD. Drain DMA,
 * reset the MAC and rebuild the existing rings. The PHY can continue
 * auto-negotiating independently while a cable is disconnected.
 */
static bool igc_recover_queues(struct igc_device *dev)
{
	u16 command = pci_read_config16(dev->pci, PCI_COMMAND);

	if (command == (u16)~0U || !(command & PCI_COMMAND_MEMORY))
		return false;
	command &= ~PCI_COMMAND_MASTER;
	command |= PCI_COMMAND_INTX_DISABLE;
	if (!igc_reset(dev) || !igc_disable_pci_interrupts(dev->pci, command))
		return false;

	igc_discard_rx(dev);
	u32 manc = igc_read32(dev->regs, IGC_MANC);

	if (manc == ~0U || (!(manc & IGC_MANC_BLOCK_PHY_RST) && !igc_set_mac_autoneg(dev)))
		return false;
	if (!igc_restore_mac(dev) || !igc_disable_queues(dev) ||
	    !igc_mask_interrupts(dev) || !igc_prepare_queues(dev))
		return false;
	return igc_enable_master(dev, command, igc_read32(dev->regs, IGC_CTRL_EXT)) &&
	       igc_start_queues(dev);
}

int igc_poll_tx(void)
{
	struct igc_device *dev = &nic;
	unsigned long flags = arch_local_irq_save();
	int ret = igc_state_error(dev);

	if (ret)
		goto out;
	ret = igc_update_link(dev);
	if (ret < 0)
		goto out;
	ret = igc_reclaim_tx(dev);
	unsigned int pending = igc_tx_pending(dev);

	if (!pending || (!dev->tx_link_lost &&
	    monotonic_time_ns() - dev->tx_progress_ns < IGC_TX_TIMEOUT))
		goto out;

	/* Block other callers during the bounded hardware waits. Keep local
	 * interrupts in their original state while resetting the controller.
	 */
	const char *reason = dev->tx_link_lost ? "link lost" : "TX completion timeout";

	dev->state = IGC_RECOVERING;
	dev->stats.tx_aborted += pending;
	arch_local_irq_restore(flags);
	pr_warn("igc: " PCI_BDF_FMT " %s, resetting queues (%u TX pending TDH=%u TDT=%u)\n",
		PCI_BDF(dev->pci), reason, pending,
		igc_read32(dev->regs, IGC_TX_QUEUE(0) + IGC_RING_HEAD),
		igc_read32(dev->regs, IGC_TX_QUEUE(0) + IGC_RING_TAIL));
	bool ok = igc_recover_queues(dev);

	flags = arch_local_irq_save();
	if (ok) {
		dev->stats.resets++;
		dev->state = IGC_RUNNING;
		if (igc_update_link(dev) < 0)
			ret = -EIO;
	} else {
		igc_runtime_failure(dev, "queue recovery failed");
		ret = -EIO;
	}
out:
	arch_local_irq_restore(flags);
	return ret;
}

static ssize_t igc_receive_frame(struct igc_device *dev, void *frame, size_t capacity)
{
	volatile union igc_rx_desc *desc = page_address(dev->rx.descriptors);
	unsigned int recycled = 0;
	ssize_t ret = 0;

	/* At most count-1 descriptors were published at the start of this poll. */
	for (unsigned int i = 0; i < IGC_RING_COUNT - 1; i++) {
		unsigned int slot = dev->rx.next_to_clean;
		u32 status = le32_to_cpu(desc[slot].wb.status_error);

		if (!(status & IGC_RXD_DD))
			break;
		io_barrier();
		u16 len = le16_to_cpu(desc[slot].wb.length);
		bool eop = (status & IGC_RXD_EOP) != 0;

		/* A standard frame fits in one descriptor. Discard all fragments
		 * of a packet that unexpectedly spans multiple buffers.
		 */
		if (eop) {
			if (dev->rx_discarding || (status & (IGC_RXD_RXE | IGC_RXD_TSIP)) ||
			    len < IGC_MIN_FRAME_LEN || len > IGC_MAX_FRAME_LEN) {
				dev->stats.rx_dropped++;
			} else if (len > capacity) {
				dev->stats.rx_dropped++;
				ret = -EMSGSIZE;
			} else {
				const u8 *buffer = (const u8 *)page_address(dev->rx.buffers) +
						   (size_t)slot * IGC_BUFFER_SIZE;

				memcpy(frame, buffer, len);
				dev->stats.rx_received++;
				ret = len;
			}
		}
		dev->rx_discarding = !eop;
		igc_post_rx_desc(dev, slot);
		dev->rx.next_to_clean = igc_next_slot(slot);
		dev->rx.next_to_use = igc_next_slot(dev->rx.next_to_use);
		recycled++;
		if (ret)
			break;
	}
	if (recycled) {
		/* Data has been copied before restoring ownership of the buffers.
		 * Moving the exclusive tail keeps one initialized slot in reserve.
		 */
		io_barrier();
		igc_write32(dev->regs, IGC_RX_QUEUE(0) + IGC_RING_TAIL, dev->rx.next_to_use);
		dev->stats.rx_recycled += recycled;
	}
	return ret;
}

ssize_t igc_poll_rx(void *frame, size_t capacity)
{
	if (!frame)
		return -EINVAL;
	unsigned long flags = arch_local_irq_save();
	ssize_t ret = igc_state_error(&nic);

	if (!ret)
		ret = igc_receive_frame(&nic, frame, capacity);
	arch_local_irq_restore(flags);
	return ret;
}

int igc_get_stats(struct igc_stats *stats)
{
	if (!stats)
		return -EINVAL;
	unsigned long flags = arch_local_irq_save();
	int err = igc_state_error(&nic);

	/* Keep the final counters accessible after a hardware failure. */
	if (!err || err == -EIO) {
		*stats = nic.stats;
		err = 0;
	}
	arch_local_irq_restore(flags);
	return err;
}

static bool igc_queue_matches(const struct igc_device *dev, const struct igc_ring *ring,
			      unsigned int base)
{
	const volatile u8 *regs = dev->regs;
	u64 address = igc_read32(regs, base + IGC_RING_BAL) |
		      (u64)igc_read32(regs, base + IGC_RING_BAH) << 32;
	u32 dctl = igc_read32(regs, base + IGC_RING_DCTL);

	return ring->descriptors && ring->buffers && address == page_to_phys(ring->descriptors) &&
	       igc_read32(regs, base + IGC_RING_LEN) == IGC_RING_BYTES &&
	       igc_read32(regs, base + IGC_RING_HEAD) < IGC_RING_COUNT &&
	       igc_read32(regs, base + IGC_RING_TAIL) == ring->next_to_use &&
	       dctl != ~0U && (dctl & IGC_RING_ENABLE);
}

bool igc_check_ready(void)
{
	const struct igc_device *dev = &nic;
	unsigned long flags = arch_local_irq_save();
	bool ok = false;

	if (dev->state != IGC_RUNNING)
		goto out;
	u16 command = pci_read_config16(dev->pci, PCI_COMMAND);
	u16 required = PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER | PCI_COMMAND_INTX_DISABLE;

	if (command == (u16)~0U || (command & required) != required ||
	    (dev->pci->msi_cap && (pci_read_config16(dev->pci, dev->pci->msi_cap + PCI_MSI_CONTROL) & PCI_MSI_ENABLE)) ||
	    (dev->pci->msix_cap && (pci_read_config16(dev->pci, dev->pci->msix_cap + PCI_MSI_CONTROL) & PCI_MSIX_ENABLE)))
		goto out;
	const volatile u8 *regs = dev->regs;
	u32 ctrl = igc_read32(regs, IGC_CTRL);
	u32 eecd = igc_read32(regs, IGC_EECD);
	u32 ctrl_ext = igc_read32(regs, IGC_CTRL_EXT);
	u32 rctl = igc_read32(regs, IGC_RCTL);
	u32 tctl = igc_read32(regs, IGC_TCTL);
	u32 rx_required = IGC_RCTL_EN | IGC_RCTL_BAM | IGC_RCTL_SECRC;
	u32 tx_required = IGC_TCTL_EN | IGC_TCTL_PSP;

	if (igc_read32(regs, IGC_STATUS) == ~0U || ctrl == ~0U ||
	    (ctrl & (IGC_CTRL_RST | IGC_CTRL_GIO_MASTER_DISABLE)) ||
	    eecd == ~0U || !(eecd & IGC_EECD_AUTO_RD) ||
	    ctrl_ext == ~0U || !(ctrl_ext & IGC_CTRL_EXT_DRV_LOAD) ||
	    igc_read32(regs, IGC_IMS) || igc_read32(regs, IGC_EIMS) ||
	    rctl == ~0U || (rctl & rx_required) != rx_required ||
	    tctl == ~0U || (tctl & tx_required) != tx_required)
		goto out;
	u32 ral = igc_read32(regs, IGC_RAL0);
	u32 rah = igc_read32(regs, IGC_RAH0);
	u8 mac[6] = { (u8)ral, (u8)(ral >> 8), (u8)(ral >> 16), (u8)(ral >> 24), (u8)rah, (u8)(rah >> 8) };
	u32 srrctl = igc_read32(regs, IGC_RX_QUEUE(0) + IGC_RING_SRRCTL);
	u32 mask = IGC_SRRCTL_BSIZEPKT_MASK | IGC_SRRCTL_DESCTYPE_MASK |
		   IGC_SRRCTL_TIMESTAMP | IGC_SRRCTL_DROP_EN;
	u32 expected = IGC_SRRCTL_BSIZEPKT(IGC_BUFFER_SIZE) | IGC_SRRCTL_ADV_ONEBUF | IGC_SRRCTL_DROP_EN;

	if (rah == ~0U || !(rah & IGC_RAH_AV) || memcmp(mac, dev->mac, sizeof(mac)) ||
	    (srrctl & mask) != expected ||
	    !igc_queue_matches(dev, &dev->rx, IGC_RX_QUEUE(0)) ||
	    !igc_queue_matches(dev, &dev->tx, IGC_TX_QUEUE(0)))
		goto out;
	for (unsigned int i = 1; i < IGC_HW_QUEUES; i++) {
		if ((igc_read32(regs, IGC_RX_QUEUE(i) + IGC_RING_DCTL) |
		     igc_read32(regs, IGC_TX_QUEUE(i) + IGC_RING_DCTL)) & IGC_RING_ENABLE)
			goto out;
	}
	ok = true;
out:
	arch_local_irq_restore(flags);
	return ok;
}

static void igc_dump_ring(const volatile u8 *regs, const struct igc_ring *ring, bool rx)
{
	const char *name = rx ? "RX" : "TX";
	unsigned int base = rx ? IGC_RX_QUEUE(0) : IGC_TX_QUEUE(0);

	if (regs)
		pr_warn("igc: %s0 base=%08x%08x len=%u head=%u tail=%u DCTL=%08x\n", name,
			igc_read32(regs, base + IGC_RING_BAH), igc_read32(regs, base + IGC_RING_BAL),
			igc_read32(regs, base + IGC_RING_LEN), igc_read32(regs, base + IGC_RING_HEAD),
			igc_read32(regs, base + IGC_RING_TAIL), igc_read32(regs, base + IGC_RING_DCTL));
	if (!ring->descriptors || !ring->buffers)
		return;
	pr_warn("igc: %s0 DMA desc=%016llx buffers=%016llx next_to_clean=%u next_to_use=%u\n", name,
		page_to_phys(ring->descriptors), page_to_phys(ring->buffers), ring->next_to_clean, ring->next_to_use);
	/* Dump the complete ring because a wraparound failure may involve any slot.
	 * These are live, read-only observations, including overlaid writeback fields.
	 */
	if (rx) {
		const volatile union igc_rx_desc *desc = page_address(ring->descriptors);

		for (unsigned int i = 0; i < IGC_RING_COUNT; i++)
			pr_warn("igc: RX[%02u] qword0=%016llx status_error=%08x length=%u vlan=%04x\n", i,
				desc[i].read.packet_addr, le32_to_cpu(desc[i].wb.status_error),
				le16_to_cpu(desc[i].wb.length), le16_to_cpu(desc[i].wb.vlan));
	} else {
		const volatile union igc_tx_desc *desc = page_address(ring->descriptors);

		for (unsigned int i = 0; i < IGC_RING_COUNT; i++)
			pr_warn("igc: TX[%02u] qword0=%016llx cmd/seed=%08x olinfo/status=%08x\n", i,
				desc[i].read.buffer_addr, le32_to_cpu(desc[i].read.cmd_type_len),
				le32_to_cpu(desc[i].wb.status));
	}
}

void igc_dump_state(void)
{
	const struct igc_device *dev = &nic;
	unsigned long flags = arch_local_irq_save();

	if (!dev->pci) {
		pr_warn("igc: no I226-V controller selected\n");
		goto out;
	}
	u16 command = pci_read_config16(dev->pci, PCI_COMMAND);
	const volatile u8 *regs = dev->regs;
	const struct igc_stats *stats = &dev->stats;

	pr_warn("igc: " PCI_BDF_FMT " state=%u PCI Command=%04x link=%u lost=%u RX fragment=%u\n",
		PCI_BDF(dev->pci), dev->state, command, dev->link_up, dev->tx_link_lost, dev->rx_discarding);
	if (dev->pci->msi_cap)
		pr_warn("igc: PCI MSI capability=%02x control=%04x\n", dev->pci->msi_cap,
			pci_read_config16(dev->pci, dev->pci->msi_cap + PCI_MSI_CONTROL));
	if (dev->pci->msix_cap)
		pr_warn("igc: PCI MSI-X capability=%02x control=%04x\n", dev->pci->msix_cap,
			pci_read_config16(dev->pci, dev->pci->msix_cap + PCI_MSI_CONTROL));
	pr_warn("igc: TX submitted=%llu completed=%llu full=%llu aborted=%llu RX received=%llu dropped=%llu recycled=%llu resets=%llu\n",
		stats->tx_submitted, stats->tx_completed, stats->tx_full, stats->tx_aborted,
		stats->rx_received, stats->rx_dropped, stats->rx_recycled, stats->resets);
	if (command == (u16)~0U || !(command & PCI_COMMAND_MEMORY))
		regs = NULL;
	if (regs) {
		pr_warn("igc: CTRL=%08x STATUS=%08x EECD=%08x CTRL_EXT=%08x RAL0=%08x RAH0=%08x\n",
			igc_read32(regs, IGC_CTRL), igc_read32(regs, IGC_STATUS), igc_read32(regs, IGC_EECD),
			igc_read32(regs, IGC_CTRL_EXT), igc_read32(regs, IGC_RAL0), igc_read32(regs, IGC_RAH0));
		pr_warn("igc: IMS=%08x EIMS=%08x RCTL=%08x TCTL=%08x SRRCTL0=%08x RLPML=%08x MRQC=%08x\n",
			igc_read32(regs, IGC_IMS), igc_read32(regs, IGC_EIMS), igc_read32(regs, IGC_RCTL),
			igc_read32(regs, IGC_TCTL), igc_read32(regs, IGC_RX_QUEUE(0) + IGC_RING_SRRCTL),
			igc_read32(regs, IGC_RLPML), igc_read32(regs, IGC_MRQC));
		for (unsigned int i = 1; i < IGC_HW_QUEUES; i++)
			pr_warn("igc: queue %u RXDCTL=%08x TXDCTL=%08x\n", i,
				igc_read32(regs, IGC_RX_QUEUE(i) + IGC_RING_DCTL),
				igc_read32(regs, IGC_TX_QUEUE(i) + IGC_RING_DCTL));
	} else {
		pr_warn("igc: BAR0 mapping unavailable\n");
	}
	igc_dump_ring(regs, &dev->rx, true);
	igc_dump_ring(regs, &dev->tx, false);
out:
	arch_local_irq_restore(flags);
}

void igc_shutdown(void)
{
	struct igc_device *dev = &nic;
	unsigned long flags = arch_local_irq_save();

	if (!dev->pci || !dev->regs)
		goto out;
	u16 command = pci_read_config16(dev->pci, PCI_COMMAND);

	if (command != (u16)~0U && (command & PCI_COMMAND_MEMORY)) {
		(void)igc_mask_interrupts(dev);
		igc_write32(dev->regs, IGC_RCTL, 0);
		igc_write32(dev->regs, IGC_TCTL, IGC_TCTL_PSP);
		(void)igc_disable_master(dev);
	}
	if (command != (u16)~0U && (command & PCI_COMMAND_MASTER))
		(void)pci_set_command(dev->pci, command & ~PCI_COMMAND_MASTER);
	dev->state = IGC_UNINITIALIZED;
out:
	arch_local_irq_restore(flags);
}
