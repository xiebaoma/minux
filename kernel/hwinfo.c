#include <minux/hwinfo.h>
#include <minux/limits.h>
#include <minux/pci.h>
#include <minux/printk.h>
#include <minux/string.h>

struct hw_info boot_hwinfo;

static void copy_bounded_str(char *dst, size_t dst_size,
			     const char *src, size_t src_len)
{
	size_t n = 0;

	if (!dst || !dst_size)
		return;
	if (!src) {
		dst[0] = '\0';
		return;
	}
	while (n + 1 < dst_size && n < src_len && src[n] != '\0') {
		dst[n] = src[n];
		n++;
	}
	dst[n] = '\0';
}

static bool is_cmdline_space(char c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

void hwinfo_init(struct hw_info *info, enum hw_firmware_type fw_type)
{
	if (!info)
		return;
	memset(info, 0, sizeof(*info));
	info->fw_type = fw_type;
	info->boot_cpu = HW_CPU_INVALID;
}

void hwinfo_set_model(struct hw_info *info, const char *model, size_t len)
{
	if (!info)
		return;
	copy_bounded_str(info->model, sizeof(info->model), model, len);
}

void hwinfo_set_cmdline(struct hw_info *info, const char *cmdline, size_t len)
{
	if (!info)
		return;
	copy_bounded_str(info->cmdline, sizeof(info->cmdline), cmdline, len);
}

const char *hwinfo_cmdline(const struct hw_info *info)
{
	return info ? info->cmdline : "";
}

bool hwinfo_cmdline_has(const struct hw_info *info, const char *token)
{
	const char *p;
	size_t token_len;

	if (!info || !token || !token[0])
		return false;
	token_len = strlen(token);
	p = info->cmdline;
	while (*p) {
		const char *start;

		while (*p && is_cmdline_space(*p))
			p++;
		start = p;
		while (*p && !is_cmdline_space(*p))
			p++;
		if ((size_t)(p - start) == token_len &&
		    memcmp(start, token, token_len) == 0)
			return true;
	}
	return false;
}

bool hwinfo_cmdline_get(const struct hw_info *info, const char *key,
			char *buf, size_t buf_size)
{
	const char *p;
	const char *found = NULL;
	size_t found_len = 0;
	size_t key_len;

	if (!info || !key || !key[0])
		return false;
	key_len = strlen(key);
	p = info->cmdline;
	while (*p) {
		const char *start;
		size_t tok_len;

		while (*p && is_cmdline_space(*p))
			p++;
		start = p;
		while (*p && !is_cmdline_space(*p))
			p++;
		tok_len = (size_t)(p - start);
		/* 同一键多次出现时以最后一次为准，与 Linux 内核命令行约定一致。 */
		if (tok_len > key_len && start[key_len] == '=' &&
		    memcmp(start, key, key_len) == 0) {
			found = start + key_len + 1;
			found_len = tok_len - key_len - 1;
		}
	}
	if (!found)
		return false;
	if (!buf)
		return true;
	if (!buf_size || found_len >= buf_size)
		return false;
	memcpy(buf, found, found_len);
	buf[found_len] = '\0';
	return true;
}

bool hwinfo_add_cpu(struct hw_info *info, u64 hw_id, bool enabled, bool is_boot)
{
	struct hw_cpu_info *cpu;

	if (!info || info->nr_cpus >= HW_MAX_CPUS)
		return false;
	cpu = &info->cpus[info->nr_cpus];
	cpu->logical_id = info->nr_cpus;
	cpu->hw_id = hw_id;
	cpu->enabled = enabled;
	if (is_boot)
		info->boot_cpu = cpu->logical_id;
	info->nr_cpus++;
	return true;
}

struct hw_device_info *hwinfo_add_device(struct hw_info *info,
					 enum hw_device_kind kind,
					 const char *name,
					 const char *compatible,
					 bool early_map)
{
	struct hw_device_info *dev;

	if (!info || info->nr_devices >= HW_MAX_DEVICES)
		return NULL;
	dev = &info->devices[info->nr_devices++];
	memset(dev, 0, sizeof(*dev));
	dev->kind = kind;
	dev->early_map = early_map;
	if (name)
		copy_bounded_str(dev->name, sizeof(dev->name), name, strlen(name));
	if (compatible)
		copy_bounded_str(dev->compatible, sizeof(dev->compatible),
				 compatible, strlen(compatible));
	return dev;
}

bool hwinfo_device_add_resource(struct hw_device_info *dev,
				enum hw_resource_type type,
				u64 start, u64 size, u32 flags)
{
	struct hw_resource *res;

	if (!dev || dev->nr_res >= HW_DEV_MAX_RES ||
	    type == HW_RES_NONE || !size || start > ULLONG_MAX - size)
		return false;
	res = &dev->res[dev->nr_res++];
	res->type = type;
	res->start = start;
	res->size = size;
	res->flags = flags;
	return true;
}

const struct hw_resource *hwinfo_device_get_resource(const struct hw_device_info *dev,
						     enum hw_resource_type type,
						     unsigned int index)
{
	unsigned int seen = 0;

	if (!dev || type == HW_RES_NONE)
		return NULL;
	for (u32 i = 0; i < dev->nr_res; i++) {
		if (dev->res[i].type != type)
			continue;
		if (seen++ == index)
			return &dev->res[i];
	}
	return NULL;
}

const struct hw_device_info *hwinfo_find_device(const struct hw_info *info,
						enum hw_device_kind kind,
						unsigned int index)
{
	unsigned int seen = 0;

	if (!info)
		return NULL;
	for (u32 i = 0; i < info->nr_devices; i++) {
		if (info->devices[i].kind != kind)
			continue;
		if (seen++ == index)
			return &info->devices[i];
	}
	return NULL;
}

bool hwinfo_add_pci_host(struct hw_info *info, const struct hw_pci_host *host)
{
	if (!info || !host || info->nr_pci_hosts >= HW_MAX_PCI_HOSTS)
		return false;
	if (host->bus_start > host->bus_end ||
	    (host->access != HW_PCI_ACCESS_ECAM && host->access != HW_PCI_ACCESS_LEGACY))
		return false;
	if (host->access == HW_PCI_ACCESS_ECAM &&
	    (host->ecam_base % PCI_ECAM_BUS_SIZE ||
	     host->ecam_size < (host->bus_end - host->bus_start + 1) * PCI_ECAM_BUS_SIZE ||
	     host->ecam_base > ULLONG_MAX - host->ecam_size))
		return false;
	for (u32 i = 0; i < info->nr_pci_hosts; i++) {
		const struct hw_pci_host *other = &info->pci_hosts[i];

		if (host->segment == other->segment && host->bus_start <= other->bus_end &&
		    other->bus_start <= host->bus_end)
			return false;
		if (host->access == HW_PCI_ACCESS_ECAM && other->access == HW_PCI_ACCESS_ECAM &&
		    host->ecam_base < other->ecam_base + other->ecam_size &&
		    other->ecam_base < host->ecam_base + host->ecam_size)
			return false;
	}
	info->pci_hosts[info->nr_pci_hosts++] = *host;
	return true;
}

static bool has_region(const struct memblock_region *regions, size_t count,
		       u64 start, u64 end)
{
	for (size_t i = 0; i < count; i++)
		if (regions[i].start == start && regions[i].end == end)
			return true;
	return false;
}

bool hwinfo_collect_early_mmio(const struct hw_info *info,
			       struct memblock_region *out,
			       size_t max_regions, size_t *nr_out)
{
	if (!info || !out || !nr_out || *nr_out > max_regions)
		return false;
	for (u32 i = 0; i < info->nr_devices; i++) {
		const struct hw_device_info *dev = &info->devices[i];

		if (!dev->early_map)
			continue;
		for (u32 j = 0; j < dev->nr_res; j++) {
			const struct hw_resource *res = &dev->res[j];
			u64 start, end;

			if (res->type != HW_RES_MMIO)
				continue;
			start = res->start;
			end = res->start + res->size;
			if (has_region(out, *nr_out, start, end))
				continue;
			if (*nr_out >= max_regions)
				return false;
			out[(*nr_out)++] = (struct memblock_region){ start, end };
		}
	}
	return true;
}

const char *hwinfo_fw_name(enum hw_firmware_type fw_type)
{
	switch (fw_type) {
	case HW_FW_FDT:
		return "FDT";
	case HW_FW_UEFI_ACPI:
		return "UEFI/ACPI";
	default:
		return "unknown";
	}
}

const char *hwinfo_console_name(enum hw_console_type type)
{
	switch (type) {
	case HW_CONSOLE_NS16550:
		return "ns16550";
	default:
		return "none";
	}
}

void hwinfo_dump(const struct hw_info *info)
{
	u32 nr_uart = 0, nr_virtio = 0, nr_rtc = 0;
	u64 boot_hw_id = 0;

	if (!info)
		return;
	if (info->boot_cpu < info->nr_cpus)
		boot_hw_id = info->cpus[info->boot_cpu].hw_id;
	pr_info("hwinfo: fw=%s, model=\"%s\", cpus=%u (boot=%u, hw_id=%llu)\n",
		hwinfo_fw_name(info->fw_type),
		info->model[0] ? info->model : "unknown",
		info->nr_cpus, info->boot_cpu, boot_hw_id);
	if (info->cmdline[0])
		pr_info("hwinfo: cmdline=\"%s\"\n", info->cmdline);
	if (info->console.type != HW_CONSOLE_NONE) {
		const char *bus = info->console.regs.type == HW_RES_PIO ? "pio" : "mmio";

		if (info->console.irq.type == HW_RES_IRQ)
			pr_info("hwinfo: console=%s %s [0x%llx, 0x%llx) irq=%llu clk=%uHz\n",
				hwinfo_console_name(info->console.type), bus,
				info->console.regs.start,
				info->console.regs.start + info->console.regs.size,
				info->console.irq.start, info->console.clock_hz);
		else
			pr_info("hwinfo: console=%s %s [0x%llx, 0x%llx) poll clk=%uHz\n",
				hwinfo_console_name(info->console.type), bus,
				info->console.regs.start,
				info->console.regs.start + info->console.regs.size,
				info->console.clock_hz);
	}
	for (u32 i = 0; i < info->nr_devices; i++) {
		if (info->devices[i].kind == HW_DEV_UART)
			nr_uart++;
		else if (info->devices[i].kind == HW_DEV_VIRTIO_MMIO)
			nr_virtio++;
		else if (info->devices[i].kind == HW_DEV_RTC)
			nr_rtc++;
	}
	pr_info("hwinfo: devices=%u (uart=%u, virtio-mmio=%u, rtc=%u), pci-hosts=%u\n",
		info->nr_devices, nr_uart, nr_virtio, nr_rtc, info->nr_pci_hosts);
	for (u32 i = 0; i < info->nr_pci_hosts; i++) {
		const struct hw_pci_host *host = &info->pci_hosts[i];

		if (host->access == HW_PCI_ACCESS_ECAM)
			pr_info("hwinfo: pci-host[%u]: ecam seg=%u bus=%u..%u [0x%llx, 0x%llx)\n",
				i, host->segment, host->bus_start, host->bus_end,
				host->ecam_base, host->ecam_base + host->ecam_size);
		else
			pr_info("hwinfo: pci-host[%u]: legacy seg=%u bus=%u..%u\n",
				i, host->segment, host->bus_start, host->bus_end);
	}
}
