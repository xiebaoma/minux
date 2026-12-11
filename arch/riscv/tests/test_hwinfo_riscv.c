#include <minux/hwinfo.h>
#include <minux/string.h>
#include "test.h"

void test_hwinfo_riscv(void)
{
	const struct hw_device_info *uart, *rtc, *dev;
	const struct hw_resource *mmio, *irq;
	struct memblock_region early_mmio[HW_MAX_DEVICES];
	size_t nr_early_mmio = 0;
	u32 virtio_count = 0;
	u32 virtio_irq_mask = 0;
	bool virtio_mmio_ok = true;

	check(boot_hwinfo.fw_type == HW_FW_FDT &&
	      strcmp(boot_hwinfo.model, "riscv-virtio,qemu") == 0,
	      "hwinfo-riscv: FDT firmware type and QEMU virt model");
	check(boot_hwinfo.firmware_blob.start < boot_hwinfo.firmware_blob.end,
	      "hwinfo-riscv: DTB physical range recorded");
	check(boot_hwinfo.nr_cpus == 1 &&
	      boot_hwinfo.boot_cpu == 0 &&
	      boot_hwinfo.cpus[0].logical_id == 0 &&
	      boot_hwinfo.cpus[0].hw_id == 0 &&
	      boot_hwinfo.cpus[0].enabled,
	      "hwinfo-riscv: single-hart CPU topology matches QEMU virt");

	check(boot_hwinfo.console.type == HW_CONSOLE_NS16550 &&
	      boot_hwinfo.console.regs.type == HW_RES_MMIO &&
	      boot_hwinfo.console.regs.start == 0x10000000ULL &&
	      boot_hwinfo.console.regs.size == 0x100ULL &&
	      boot_hwinfo.console.irq.type == HW_RES_IRQ &&
	      boot_hwinfo.console.irq.start == 10ULL &&
	      boot_hwinfo.console.clock_hz == 3686400U &&
	      boot_hwinfo.console.reg_shift == 0 &&
	      boot_hwinfo.console.reg_width == 1,
	      "hwinfo-riscv: ns16550a console MMIO, IRQ and clock match QEMU virt");

	uart = hwinfo_find_device(&boot_hwinfo, HW_DEV_UART, 0);
	check(uart != NULL &&
	      hwinfo_find_device(&boot_hwinfo, HW_DEV_UART, 1) == NULL &&
	      uart->early_map &&
	      strcmp(uart->compatible, "ns16550a") == 0,
	      "hwinfo-riscv: UART platform device matches console");

	for (unsigned int i = 0;
	     (dev = hwinfo_find_device(&boot_hwinfo, HW_DEV_VIRTIO_MMIO, i)) != NULL;
	     i++) {
		mmio = hwinfo_device_get_resource(dev, HW_RES_MMIO, 0);
		irq = hwinfo_device_get_resource(dev, HW_RES_IRQ, 0);
		virtio_count++;
		if (!dev->early_map || strcmp(dev->compatible, "virtio,mmio") != 0 ||
		    !mmio || mmio->size != 0x1000ULL ||
		    mmio->start < 0x10001000ULL || mmio->start > 0x10008000ULL ||
		    !irq || irq->start < 1 || irq->start > 8)
			virtio_mmio_ok = false;
		else
			virtio_irq_mask |= 1U << irq->start;
	}
	check(virtio_count == 8 && virtio_mmio_ok && virtio_irq_mask == 0x1feU,
	      "hwinfo-riscv: 8 virtio-mmio slots with MMIO and PLIC IRQs 1..8");

	rtc = hwinfo_find_device(&boot_hwinfo, HW_DEV_RTC, 0);
	mmio = hwinfo_device_get_resource(rtc, HW_RES_MMIO, 0);
	irq = hwinfo_device_get_resource(rtc, HW_RES_IRQ, 0);
	check(rtc != NULL && !rtc->early_map &&
	      strcmp(rtc->compatible, "google,goldfish-rtc") == 0 &&
	      mmio != NULL && mmio->start == 0x101000ULL && mmio->size == 0x1000ULL &&
	      irq != NULL && irq->start == 11ULL,
	      "hwinfo-riscv: goldfish-rtc discovered without early MMIO mapping");

	check(boot_hwinfo.nr_pci_hosts == 1 &&
	      boot_hwinfo.pci_hosts[0].access == HW_PCI_ACCESS_ECAM &&
	      boot_hwinfo.pci_hosts[0].segment == 0 &&
	      boot_hwinfo.pci_hosts[0].bus_start == 0 &&
	      boot_hwinfo.pci_hosts[0].bus_end == 255 &&
	      boot_hwinfo.pci_hosts[0].ecam_base == 0x30000000ULL &&
	      boot_hwinfo.pci_hosts[0].ecam_size == 0x10000000ULL,
	      "hwinfo-riscv: PCIe ECAM host bridge matches QEMU virt /soc/pci@30000000");

	check(hwinfo_collect_early_mmio(&boot_hwinfo, early_mmio,
					HW_MAX_DEVICES, &nr_early_mmio) &&
	      nr_early_mmio == 9,
	      "hwinfo-riscv: early MMIO collection includes only UART and 8 virtio-mmio slots");
}
