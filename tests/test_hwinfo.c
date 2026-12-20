#include <minux/hwinfo.h>
#include <minux/limits.h>
#include <minux/string.h>
#include "test.h"

static void test_hwinfo_cmdline(void)
{
	static struct hw_info info;
	static char long_cmdline[HW_CMDLINE_MAX + 32];
	char val[32];

	hwinfo_init(&info, HW_FW_FDT);
	check(hwinfo_cmdline(&info)[0] == '\0' &&
	      !hwinfo_cmdline_has(&info, "quiet") &&
	      !hwinfo_cmdline_get(&info, "ip", val, sizeof(val)),
	      "hwinfo: empty cmdline returns no tokens or keys");

	hwinfo_set_cmdline(&info, "  quiet console=ttyS0 ip=10.0.2.15 ip=192.168.77.2/24\tminux.test=net  ",
			   74);
	check(hwinfo_cmdline_has(&info, "quiet") &&
	      hwinfo_cmdline_has(&info, "console=ttyS0") &&
	      !hwinfo_cmdline_has(&info, "console") &&
	      !hwinfo_cmdline_has(&info, "minux.test"),
	      "hwinfo: cmdline_has matches whole whitespace-delimited tokens");
	check(hwinfo_cmdline_get(&info, "console", val, sizeof(val)) &&
	      strcmp(val, "ttyS0") == 0,
	      "hwinfo: cmdline_get extracts key=value");
	check(hwinfo_cmdline_get(&info, "ip", val, sizeof(val)) &&
	      strcmp(val, "192.168.77.2/24") == 0,
	      "hwinfo: cmdline_get prefers the last occurrence of a repeated key");
	check(hwinfo_cmdline_get(&info, "minux.test", NULL, 0) &&
	      !hwinfo_cmdline_get(&info, "ip", val, 4) &&
	      !hwinfo_cmdline_get(&info, "missing", val, sizeof(val)),
	      "hwinfo: cmdline_get rejects small buffers and missing keys");

	memset(long_cmdline, 'a', sizeof(long_cmdline));
	hwinfo_set_cmdline(&info, long_cmdline, sizeof(long_cmdline));
	check(strlen(info.cmdline) == HW_CMDLINE_MAX - 1,
	      "hwinfo: overlong cmdline is safely truncated and NUL-terminated");
}

static void test_hwinfo_resources(void)
{
	static struct hw_info info;
	struct hw_device_info *dev;
	const struct hw_resource *res;
	struct hw_pci_host host;
	struct memblock_region mmio[4];
	size_t nr_mmio;
	bool ok = true;

	hwinfo_init(&info, HW_FW_UEFI_ACPI);
	hwinfo_set_model(&info, "test-board", 10);
	check(info.fw_type == HW_FW_UEFI_ACPI &&
	      strcmp(info.model, "test-board") == 0 &&
	      info.boot_cpu == HW_CPU_INVALID,
	      "hwinfo: init resets fields and records firmware type and model");

	for (u32 i = 0; i < HW_MAX_CPUS; i++)
		ok &= hwinfo_add_cpu(&info, 100 + i, true, i == 2);
	check(ok && !hwinfo_add_cpu(&info, 999, true, false) &&
	      info.nr_cpus == HW_MAX_CPUS && info.boot_cpu == 2 &&
	      info.cpus[2].hw_id == 102,
	      "hwinfo: add_cpu tracks boot_cpu and enforces HW_MAX_CPUS");

	dev = hwinfo_add_device(&info, HW_DEV_UART, "com1", "ns16550", true);
	check(dev != NULL &&
	      hwinfo_device_add_resource(dev, HW_RES_PIO, 0x3f8, 8, 0) &&
	      hwinfo_device_add_resource(dev, HW_RES_IRQ, 4, 1, HW_IRQ_FLAG_EDGE) &&
	      !hwinfo_device_add_resource(dev, HW_RES_MMIO, 0, 0, 0) &&
	      !hwinfo_device_add_resource(dev, HW_RES_MMIO, ULLONG_MAX, 1, 0),
	      "hwinfo: device resource insertion accepts PIO/IRQ and rejects invalid ranges");

	dev = hwinfo_add_device(&info, HW_DEV_VIRTIO_MMIO, "v0", "virtio,mmio", true);
	check(dev != NULL &&
	      hwinfo_device_add_resource(dev, HW_RES_MMIO, 0x10001000, 0x1000, 0) &&
	      hwinfo_device_add_resource(dev, HW_RES_IRQ, 1, 1, 0),
	      "hwinfo: add early-mapped MMIO device");

	dev = hwinfo_add_device(&info, HW_DEV_RTC, "rtc0", "rtc", false);
	check(dev != NULL &&
	      hwinfo_device_add_resource(dev, HW_RES_MMIO, 0x101000, 0x1000, 0),
	      "hwinfo: add non-early-mapped MMIO device");

	check(hwinfo_find_device(&info, HW_DEV_UART, 0) == &info.devices[0] &&
	      hwinfo_find_device(&info, HW_DEV_UART, 1) == NULL &&
	      hwinfo_find_device(&info, HW_DEV_VIRTIO_MMIO, 0) == &info.devices[1],
	      "hwinfo: find_device locates platform devices by kind and index");
	res = hwinfo_device_get_resource(&info.devices[0], HW_RES_IRQ, 0);
	check(res != NULL && res->start == 4 && res->flags == HW_IRQ_FLAG_EDGE &&
	      hwinfo_device_get_resource(&info.devices[0], HW_RES_MMIO, 0) == NULL,
	      "hwinfo: device_get_resource filters by resource type");

	mmio[0] = (struct memblock_region){ 0x0c000000, 0x0c600000 };
	nr_mmio = 1;
	check(hwinfo_collect_early_mmio(&info, mmio, 4, &nr_mmio) &&
	      nr_mmio == 2 &&
	      mmio[1].start == 0x10001000 && mmio[1].end == 0x10002000,
	      "hwinfo: collect_early_mmio appends only early_map MMIO regions");
	check(hwinfo_collect_early_mmio(&info, mmio, 4, &nr_mmio) && nr_mmio == 2,
	      "hwinfo: collect_early_mmio skips duplicate regions");

	host = (struct hw_pci_host){
		.access = HW_PCI_ACCESS_ECAM,
		.segment = 0,
		.bus_start = 0,
		.bus_end = 255,
		.ecam_base = 0xe0000000ULL,
		.ecam_size = 0x10000000ULL,
	};
	check(hwinfo_add_pci_host(&info, &host) && info.nr_pci_hosts == 1,
	      "hwinfo: add_pci_host records valid ECAM host");
	host.bus_start = 10;
	host.bus_end = 5;
	check(!hwinfo_add_pci_host(&info, &host),
	      "hwinfo: add_pci_host rejects inverted bus range");
	host.bus_start = 0;
	host.ecam_size = 0;
	check(!hwinfo_add_pci_host(&info, &host),
	      "hwinfo: add_pci_host rejects zero-sized ECAM window");
	host.bus_end = 255;
	host.ecam_base = 0xc0000000ULL;
	host.ecam_size = 0x10000000ULL;
	check(!hwinfo_add_pci_host(&info, &host),
	      "hwinfo: add_pci_host rejects overlapping buses in the same segment");
	host.segment = 1;
	host.ecam_size = 0x100000ULL;
	check(!hwinfo_add_pci_host(&info, &host),
	      "hwinfo: add_pci_host rejects an ECAM window smaller than its bus range");
	host.bus_start = 32;
	host.bus_end = 32;
	host.ecam_base = 0xe2000000ULL;
	check(!hwinfo_add_pci_host(&info, &host),
	      "hwinfo: add_pci_host rejects physical ECAM overlaps between segments");
	host.ecam_base = 0xc0001000ULL;
	check(!hwinfo_add_pci_host(&info, &host),
	      "hwinfo: add_pci_host rejects an unaligned ECAM window");
	host.ecam_base = 0xc0000000ULL;
	check(hwinfo_add_pci_host(&info, &host) && info.nr_pci_hosts == 2 &&
	      info.pci_hosts[1].segment == 1 && info.pci_hosts[1].bus_start == 32,
	      "hwinfo: add_pci_host accepts a separate segment with a nonzero start bus");
}

static void test_hwinfo_boot_invariants(void)
{
	bool devices_ok = true;
	bool pci_ok = true;

	check(boot_hwinfo.fw_type != HW_FW_UNKNOWN &&
	      boot_hwinfo.model[0] != '\0',
	      "hwinfo: boot firmware type and platform model are populated");
	check(boot_hwinfo.kernel.start < boot_hwinfo.kernel.end,
	      "hwinfo: boot kernel physical range is valid");
	check(boot_hwinfo.nr_cpus >= 1 &&
	      boot_hwinfo.boot_cpu < boot_hwinfo.nr_cpus &&
	      boot_hwinfo.cpus[boot_hwinfo.boot_cpu].enabled,
	      "hwinfo: boot CPU topology is valid");
	check(boot_hwinfo.console.type != HW_CONSOLE_NONE &&
	      (boot_hwinfo.console.regs.type == HW_RES_MMIO ||
	       boot_hwinfo.console.regs.type == HW_RES_PIO) &&
	      boot_hwinfo.console.regs.size > 0,
	      "hwinfo: boot console descriptor has valid register resource");

	for (u32 i = 0; i < boot_hwinfo.nr_devices; i++) {
		const struct hw_device_info *dev = &boot_hwinfo.devices[i];

		if (!dev->name[0] || dev->nr_res > HW_DEV_MAX_RES)
			devices_ok = false;
		for (u32 j = 0; j < dev->nr_res; j++) {
			if (dev->res[j].type == HW_RES_NONE || !dev->res[j].size)
				devices_ok = false;
		}
	}
	check(devices_ok, "hwinfo: all discovered platform devices have valid resources");

	for (u32 i = 0; i < boot_hwinfo.nr_pci_hosts; i++) {
		const struct hw_pci_host *host = &boot_hwinfo.pci_hosts[i];

		if (host->access == HW_PCI_ACCESS_NONE ||
		    host->bus_start > host->bus_end ||
		    (host->access == HW_PCI_ACCESS_ECAM && !host->ecam_size))
			pci_ok = false;
	}
	check(pci_ok, "hwinfo: all discovered PCI host bridges are valid");
}

void test_hwinfo(void)
{
	test_hwinfo_cmdline();
	test_hwinfo_resources();
	test_hwinfo_boot_invariants();
}
