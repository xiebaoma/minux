#include <asm/page.h>
#include <asm/plic.h>
#include <asm/selftest.h>
#include <asm/timer.h>
#include <asm/uart.h>
#include <asm/virt.h>
#include <minux/block.h>
#include <minux/errno.h>
#include <minux/fdt.h>
#include <minux/hwinfo.h>
#include <minux/init.h>
#include <minux/ipv4.h>
#include <minux/limits.h>
#include <minux/netdevice.h>
#include <minux/panic.h>
#include <minux/printk.h>
#include <minux/string.h>
#include <minux/virtio_blk.h>
#include <minux/virtio_net.h>

#define STDOUT_PATH_MAX 64

struct pending_dev_irq {
	bool has_irq;
	u32 irq;
	u32 parent;
};

struct pending_uart_meta {
	u32 dev_index;
	u32 clock_hz;
	u8 reg_shift;
	u8 reg_width;
};

struct soc_node_scan {
	const char *name;
	const void *reg;
	u32 reg_len;
	bool enabled;
	bool is_plic;
	bool is_uart;
	bool is_virtio_mmio;
	bool is_rtc;
	bool is_pci_ecam;
	bool has_irq;
	u32 irq;
	u32 irq_parent;
	u32 clock_hz;
	u8 reg_shift;
	u8 reg_width;
	u32 bus_start;
	u32 bus_end;
	u32 pci_domain;
	u32 plic_phandle;
	u32 plic_ndev;
	u32 plic_s_context;
};

/* fdt_walk 的回调没有私有参数；启动时只有一个 hart 顺序执行探测。 */
static struct hw_info *probe_hw;
static struct riscv_plic_info *probe_plic;
static bool in_soc, in_chosen, soc_has_ranges, plic_found;
static u32 soc_address_cells, soc_size_cells;
static char stdout_path[STDOUT_PATH_MAX];
static struct soc_node_scan node_scan;
static struct pending_dev_irq pending_irqs[HW_MAX_DEVICES];
static struct pending_uart_meta pending_uarts[HW_MAX_DEVICES];
static u32 nr_pending_uarts;
static u32 virtio_net_irq;

/*
 * compatible 属性是一个或多个以 '\0' 分隔的字符串，例如
 * "sifive,plic-1.0.0\0riscv,plic0\0"。
 */
static bool compatible_has(const void *value, u32 len, const char *wanted)
{
	const char *strings = value;
	size_t wanted_len = strlen(wanted);

	for (u32 off = 0; off < len;) {
		u32 end = off;

		while (end < len && strings[end] != '\0')
			end++;
		if (end == len)
			return false;
		if (end - off == wanted_len &&
		    memcmp(strings + off, wanted, wanted_len) == 0)
			return true;
		off = end + 1;
	}
	return false;
}

static bool fdt_status_enabled(const void *value, u32 len)
{
	return (len == sizeof("ok") && memcmp(value, "ok", len) == 0) ||
	       (len == sizeof("okay") && memcmp(value, "okay", len) == 0);
}

static void read_soc_reg(const void *value, u32 len, u64 *base, u64 *size)
{
	u32 address_len = soc_address_cells * 4;
	u32 size_len = soc_size_cells * 4;

	if (soc_address_cells < 1 || soc_address_cells > 2 ||
	    soc_size_cells < 1 || soc_size_cells > 2 ||
	    len != address_len + size_len ||
	    !fdt_read_cells(value, address_len, soc_address_cells, base) ||
	    !fdt_read_cells((const u8 *)value + address_len, size_len,
			    soc_size_cells, size) ||
	    !*size || *base > ULLONG_MAX - *size)
		panic("invalid QEMU virt /soc reg");
}

static void copy_stdout_path(const void *value, u32 len)
{
	const char *src = value;
	size_t n = 0;

	while (n + 1 < sizeof(stdout_path) && n < len &&
	       src[n] != '\0' && src[n] != ':') {
		stdout_path[n] = src[n];
		n++;
	}
	stdout_path[n] = '\0';
}

static bool stdout_matches_soc_node(const char *path, const char *node_name)
{
	if (!path || strncmp(path, "/soc/", 5) != 0)
		return false;
	return strcmp(path + 5, node_name) == 0;
}

static void probe_node(const char *name, unsigned int depth)
{
	if (depth == 1) {
		in_soc = strcmp(name, "soc") == 0;
		in_chosen = strcmp(name, "chosen") == 0;
	}
	if (depth == 2 && in_soc) {
		node_scan = (struct soc_node_scan){
			.name = name,
			.enabled = true,
			.reg_width = 1,
			.bus_start = 0,
			.bus_end = 255,
			.plic_s_context = ~0U,
		};
	}
}

static void probe_property(const char *name, const void *value,
			   u32 len, unsigned int depth)
{
	if (depth == 1 && in_chosen) {
		if (strcmp(name, "stdout-path") == 0)
			copy_stdout_path(value, len);
		return;
	}
	if (depth == 1 && in_soc) {
		if (strcmp(name, "#address-cells") == 0) {
			if (!fdt_read_u32(value, len, &soc_address_cells))
				panic("invalid /soc/#address-cells");
		} else if (strcmp(name, "#size-cells") == 0) {
			if (!fdt_read_u32(value, len, &soc_size_cells))
				panic("invalid /soc/#size-cells");
		} else if (strcmp(name, "ranges") == 0) {
			/* 空 ranges 表示子设备地址与父总线地址相同。 */
			if (len)
				panic("unsupported /soc address translation");
			soc_has_ranges = true;
		}
		return;
	}
	if (depth != 2 || !in_soc)
		return;

	if (strcmp(name, "compatible") == 0) {
		node_scan.is_plic = compatible_has(value, len, "sifive,plic-1.0.0");
		node_scan.is_uart = compatible_has(value, len, "ns16550a");
		node_scan.is_virtio_mmio = compatible_has(value, len, "virtio,mmio");
		node_scan.is_rtc = compatible_has(value, len, "google,goldfish-rtc");
		node_scan.is_pci_ecam = compatible_has(value, len, "pci-host-ecam-generic");
	} else if (strcmp(name, "reg") == 0) {
		node_scan.reg = value;
		node_scan.reg_len = len;
	} else if (strcmp(name, "status") == 0) {
		node_scan.enabled = fdt_status_enabled(value, len);
	} else if (strcmp(name, "interrupts") == 0) {
		u32 irq;

		if (fdt_read_u32(value, len, &irq)) {
			node_scan.has_irq = true;
			node_scan.irq = irq;
		}
	} else if (strcmp(name, "interrupt-parent") == 0) {
		if (!fdt_read_u32(value, len, &node_scan.irq_parent))
			node_scan.irq_parent = 0;
	} else if (strcmp(name, "clock-frequency") == 0) {
		fdt_read_u32(value, len, &node_scan.clock_hz);
	} else if (strcmp(name, "reg-shift") == 0) {
		u32 shift;

		if (fdt_read_u32(value, len, &shift) && shift <= 3)
			node_scan.reg_shift = (u8)shift;
	} else if (strcmp(name, "reg-io-width") == 0) {
		u32 width;

		if (fdt_read_u32(value, len, &width) &&
		    (width == 1 || width == 2 || width == 4))
			node_scan.reg_width = (u8)width;
	} else if (strcmp(name, "bus-range") == 0) {
		const u8 *p = value;

		if (len != 8 ||
		    !fdt_read_u32(p, 4, &node_scan.bus_start) ||
		    !fdt_read_u32(p + 4, 4, &node_scan.bus_end))
			panic("invalid PCI bus-range in FDT");
	} else if (strcmp(name, "linux,pci-domain") == 0) {
		if (!fdt_read_u32(value, len, &node_scan.pci_domain) ||
		    node_scan.pci_domain > 0xffffU)
			panic("invalid PCI domain in FDT");
	} else if (strcmp(name, "phandle") == 0) {
		fdt_read_u32(value, len, &node_scan.plic_phandle);
	} else if (strcmp(name, "riscv,ndev") == 0) {
		fdt_read_u32(value, len, &node_scan.plic_ndev);
	} else if (strcmp(name, "interrupts-extended") == 0) {
		const u8 *p = value;

		/* QEMU 的 cpu-intc 使用一个中断 cell：每项是 phandle、cause。 */
		if (!len || len % 8)
			panic("invalid PLIC interrupts-extended");
		for (u32 off = 0; off < len; off += 8) {
			u32 cause;

			if (!fdt_read_u32(p + off + 4, 4, &cause))
				panic("invalid PLIC interrupt cause");
			if (cause == 9) { /* S 模式外部中断 */
				if (node_scan.plic_s_context != ~0U)
					panic("multiple PLIC S contexts");
				node_scan.plic_s_context = off / 8;
			}
		}
	}
}

static void record_platform_device(enum hw_device_kind kind,
				   const char *compatible, bool early_map,
				   u64 base, u64 size)
{
	u32 index = probe_hw->nr_devices;
	struct hw_device_info *dev =
		hwinfo_add_device(probe_hw, kind, node_scan.name, compatible, early_map);

	if (!dev)
		panic("too many platform devices in FDT");
	if (!hwinfo_device_add_resource(dev, HW_RES_MMIO, base, size, 0))
		panic("cannot record MMIO resource for %s", node_scan.name);
	pending_irqs[index] = (struct pending_dev_irq){
		.has_irq = node_scan.has_irq,
		.irq = node_scan.irq,
		.parent = node_scan.irq_parent,
	};
	if (kind == HW_DEV_UART) {
		pending_uarts[nr_pending_uarts++] = (struct pending_uart_meta){
			.dev_index = index,
			.clock_hz = node_scan.clock_hz,
			.reg_shift = node_scan.reg_shift,
			.reg_width = node_scan.reg_width,
		};
	}
}

static void finish_device(unsigned int depth)
{
	u64 base, size;

	if (depth != 2 || !in_soc || !node_scan.enabled)
		return;
	if (node_scan.is_plic) {
		if (!node_scan.reg)
			panic("missing PLIC reg in FDT");
		read_soc_reg(node_scan.reg, node_scan.reg_len, &base, &size);
		if (base > ULONG_MAX || size > ULONG_MAX || base > ULONG_MAX - size)
			panic("PLIC MMIO outside addressable range");
		probe_plic->base = (uintptr_t)base;
		probe_plic->size = (size_t)size;
		probe_plic->phandle = node_scan.plic_phandle;
		probe_plic->ndev = node_scan.plic_ndev;
		probe_plic->s_context = node_scan.plic_s_context;
		plic_found = true;
		return;
	}
	if (node_scan.is_uart) {
		if (!node_scan.reg)
			panic("missing UART reg in FDT");
		read_soc_reg(node_scan.reg, node_scan.reg_len, &base, &size);
		record_platform_device(HW_DEV_UART, "ns16550a", true, base, size);
		return;
	}
	if (node_scan.is_virtio_mmio) {
		if (!node_scan.reg)
			panic("missing virtio-mmio reg in FDT");
		read_soc_reg(node_scan.reg, node_scan.reg_len, &base, &size);
		record_platform_device(HW_DEV_VIRTIO_MMIO, "virtio,mmio", true, base, size);
		return;
	}
	if (node_scan.is_rtc) {
		if (!node_scan.reg)
			panic("missing RTC reg in FDT");
		read_soc_reg(node_scan.reg, node_scan.reg_len, &base, &size);
		record_platform_device(HW_DEV_RTC, "google,goldfish-rtc", false, base, size);
		return;
	}
	if (node_scan.is_pci_ecam) {
		struct hw_pci_host host;

		if (!node_scan.reg || node_scan.bus_start > node_scan.bus_end ||
		    node_scan.bus_end > 255)
			panic("invalid PCIe ECAM host in FDT");
		read_soc_reg(node_scan.reg, node_scan.reg_len, &base, &size);
		host = (struct hw_pci_host){
			.access = HW_PCI_ACCESS_ECAM,
			.segment = (u16)node_scan.pci_domain,
			.bus_start = (u8)node_scan.bus_start,
			.bus_end = (u8)node_scan.bus_end,
			.ecam_base = base,
			.ecam_size = size,
		};
		if (!hwinfo_add_pci_host(probe_hw, &host))
			panic("too many PCI host bridges in FDT");
	}
}

void virt_probe_devices(const void *dtb, unsigned long hartid,
			struct hw_info *hw, struct riscv_plic_info *plic)
{
	const struct pending_uart_meta *selected_uart = NULL;
	const struct hw_resource *uart_mmio, *uart_irq;

	if (hartid != 0 || !hw || !plic)
		panic("only QEMU virt hart 0 is supported");
	memset(plic, 0, sizeof(*plic));
	memset(pending_irqs, 0, sizeof(pending_irqs));
	nr_pending_uarts = 0;
	stdout_path[0] = '\0';
	probe_hw = hw;
	probe_plic = plic;
	in_soc = false;
	in_chosen = false;
	soc_has_ranges = false;
	plic_found = false;
	plic->s_context = ~0U;
	/* DT 规范的默认值；QEMU /soc 会显式覆盖为 2、2。 */
	soc_address_cells = 2;
	soc_size_cells = 1;

	if (!fdt_walk(dtb, probe_node, probe_property, finish_device))
		panic("invalid FDT while probing QEMU virt devices");

	if (!soc_has_ranges || !plic_found || !plic->phandle ||
	    !plic->base || plic->s_context == ~0U || !plic->ndev ||
	    plic->size < 0x200008UL + plic->s_context * 0x1000UL)
		panic("missing or unsupported QEMU virt PLIC");

	/* PLIC 节点可能晚于外设出现，遍历结束后再统一校验并挂载中断资源。 */
	for (u32 i = 0; i < hw->nr_devices; i++) {
		if (!pending_irqs[i].has_irq ||
		    pending_irqs[i].parent != plic->phandle ||
		    !pending_irqs[i].irq ||
		    pending_irqs[i].irq > plic->ndev)
			continue;
		if (!hwinfo_device_add_resource(&hw->devices[i], HW_RES_IRQ,
						pending_irqs[i].irq, 1, 0))
			panic("cannot record IRQ resource for %s", hw->devices[i].name);
	}

	/* 优先选用 /chosen/stdout-path 指向的串口，否则回退到首个 ns16550a。 */
	for (u32 i = 0; i < nr_pending_uarts; i++) {
		const struct hw_device_info *dev = &hw->devices[pending_uarts[i].dev_index];

		if (!selected_uart || stdout_matches_soc_node(stdout_path, dev->name))
			selected_uart = &pending_uarts[i];
	}
	if (!selected_uart)
		panic("missing QEMU virt UART console");
	uart_mmio = hwinfo_device_get_resource(&hw->devices[selected_uart->dev_index],
					       HW_RES_MMIO, 0);
	uart_irq = hwinfo_device_get_resource(&hw->devices[selected_uart->dev_index],
					      HW_RES_IRQ, 0);
	if (!uart_mmio || uart_mmio->size < 8 || !uart_irq)
		panic("missing or unsupported QEMU virt UART resources");
	hw->console = (struct hw_console_info){
		.type = HW_CONSOLE_NS16550,
		.regs = *uart_mmio,
		.irq = *uart_irq,
		.clock_hz = selected_uart->clock_hz,
		.reg_shift = selected_uart->reg_shift,
		.reg_width = selected_uart->reg_width,
	};

	probe_hw = NULL;
	probe_plic = NULL;
}

static struct block_device *probe_virtio_disk(size_t index, int *probe_err)
{
	const struct hw_device_info *dev;
	size_t found = 0;

	for (unsigned int i = 0;
	     (dev = hwinfo_find_device(&boot_hwinfo, HW_DEV_VIRTIO_MMIO, i)) != NULL;
	     i++) {
		const struct hw_resource *mmio =
			hwinfo_device_get_resource(dev, HW_RES_MMIO, 0);
		uintptr_t regs;
		struct block_device *disk;
		int err;

		if (!mmio)
			continue;
		regs = (uintptr_t)arch_phys_to_virt(mmio->start);
		err = virtio_blk_probe(regs, (size_t)mmio->size,
				       virt_boot.timebase_frequency, &disk);
		if (err == -ENODEV)
			continue;
		if (err) {
			if (probe_err)
				*probe_err = err;
			return NULL;
		}
		if (found++ == index)
			return disk;
	}
	return NULL;
}

struct block_device *platform_probe_boot_disk(void)
{
	int err = 0;
	struct block_device *disk = probe_virtio_disk(0, &err);

	if (!disk) {
		if (err)
			pr_err("virtio-blk: probe failed: %d\n", err);
		return NULL;
	}
	pr_info("virtio-blk: %llu sectors of %u bytes, %s\n",
		disk->sectors, BLK_SECTOR_SIZE,
		disk->read_only ? "read-only" : "read-write");
	return disk;
}

#ifdef CONFIG_SELFTEST
struct block_device *arch_probe_test_disk(size_t index)
{
	return probe_virtio_disk(index, NULL);
}
#endif

static void probe_virtio_net(void)
{
	const struct hw_device_info *dev;

	for (unsigned int i = 0;
	     (dev = hwinfo_find_device(&boot_hwinfo, HW_DEV_VIRTIO_MMIO, i)) != NULL;
	     i++) {
		const struct hw_resource *mmio =
			hwinfo_device_get_resource(dev, HW_RES_MMIO, 0);
		const struct hw_resource *irq =
			hwinfo_device_get_resource(dev, HW_RES_IRQ, 0);
		struct net_device *nic;
		uintptr_t regs;
		int err;

		if (!mmio || !irq || irq->start == boot_hwinfo.console.irq.start)
			continue;
		regs = (uintptr_t)arch_phys_to_virt(mmio->start);
		err = virtio_net_probe(regs, (size_t)mmio->size,
				       virt_boot.timebase_frequency, &nic);
		if (err == -ENODEV)
			continue;
		if (err) {
			pr_err("virtio-net: probe failed: %d\n", err);
			return;
		}
		nic->ipv4 = (struct ipv4_config) {
			.addr = IPV4_ADDR(10, 0, 2, 15),
			.netmask = IPV4_ADDR(255, 255, 255, 0),
			.gateway = IPV4_ADDR(10, 0, 2, 2),
		};
		virtio_net_irq = (u32)irq->start;
		plic_enable_irq(virtio_net_irq);
		pr_info("virtio-net: eth0, IRQ %u\n", virtio_net_irq);
		return;
	}
}

bool virt_handle_irq(u32 irq)
{
	if (irq == uart_irq_number())
		uart_handle_interrupt();
	else if (irq == virtio_net_irq)
		virtio_net_handle_interrupt();
	else
		return false;
	return true;
}

void platform_init_irqs(void)
{
	const struct riscv_plic_info *plic = &virt_boot.plic;
	const struct hw_console_info *console = &boot_hwinfo.console;

	pr_info("PLIC: base=0x%lx, S context=%u; UART: base=0x%llx, IRQ=%llu\n",
		plic->base, plic->s_context, console->regs.start, console->irq.start);
	plic_init(plic);
	uart_init(console);
	probe_virtio_net();
	timer_init(virt_boot.timebase_frequency);
	pr_info("timer: %u Hz, timebase: %u Hz\n", TIMER_HZ, virt_boot.timebase_frequency);
}
