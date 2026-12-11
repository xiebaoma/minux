#include <asm/trap.h>
#include <asm/virt.h>
#include <minux/console.h>
#include <minux/fdt.h>
#include <minux/hwinfo.h>
#include <minux/init.h>
#include <minux/limits.h>
#include <minux/memblock.h>
#include <minux/paging.h>
#include <minux/panic.h>
#include <minux/printk.h>
#include <minux/string.h>

/* 设备树规范规定：父节点没有写这两个属性时，默认分别为 2 和 1。 */
static u32 root_address_cells = 2;
static u32 root_size_cells = 1;
static u32 reserved_address_cells;
static u32 reserved_size_cells;
static u32 cpus_address_cells = 1;
static unsigned long boot_hartid;
static bool current_root_child_is_memory;
static bool current_root_child_is_reserved;
static bool current_root_child_is_cpus;
static bool current_root_child_is_chosen;
static bool reserved_available;
static bool reserved_needs_translation;
static bool has_initrd_start;
static bool has_initrd_end;
static u64 initrd_start;
static u64 initrd_end;
struct virt_boot_info virt_boot;

static struct memory_node {
	const char *name;
	const void *reg;
	u32 reg_len;
	bool has_size;
	bool available;
} memory_node;

static struct cpu_node {
	const void *reg;
	u32 reg_len;
	bool is_cpu;
	bool available;
} cpu_node;

static bool fdt_status_available(const void *value, u32 len)
{
	return (len == sizeof("okay") && memcmp(value, "okay", len) == 0) ||
	       (len == sizeof("ok") && memcmp(value, "ok", len) == 0);
}

static bool fdt_read_addr_prop(const void *value, u32 len, u64 *result)
{
	if (len == 4)
		return fdt_read_cells(value, len, 1, result);
	if (len == 8)
		return fdt_read_cells(value, len, 2, result);
	return false;
}

static void scan_fdt_node(const char *name, unsigned int depth)
{
	/* 调试时展示根、第一层节点，以及 /reserved-memory 的子节点。 */
	if (depth <= 1 || (depth == 2 && current_root_child_is_reserved))
		pr_debug("FDT node: %s\n", depth == 0 ? "/" : name);
	if (depth == 1) {
		current_root_child_is_memory =
			strcmp(name, "memory") == 0 ||
			strncmp(name, "memory@", 7) == 0;
		current_root_child_is_reserved =
			strcmp(name, "reserved-memory") == 0;
		current_root_child_is_cpus = strcmp(name, "cpus") == 0;
		current_root_child_is_chosen = strcmp(name, "chosen") == 0;
		if (current_root_child_is_reserved) {
			reserved_address_cells = root_address_cells;
			reserved_size_cells = root_size_cells;
			reserved_available = true;
			reserved_needs_translation = false;
		}
		if (current_root_child_is_cpus)
			cpus_address_cells = 1;
	}
	if ((depth == 1 && current_root_child_is_memory) ||
	    (depth == 2 && current_root_child_is_reserved))
		memory_node = (struct memory_node){ .name = name, .available = true };
	if (depth == 2 && current_root_child_is_cpus)
		cpu_node = (struct cpu_node){ .available = true };
}

static void add_reg_ranges(const void *value, u32 len, u32 address_cells,
			   u32 size_cells, bool reserved)
{
	const char *kind = reserved ? "FDT reserved-memory" : "physical RAM";
	const u8 *p = value;
	u32 address_bytes, size_bytes, entry_bytes;

	/* 当前只处理能装入 u64 的 1 或 2 个 cell。 */
	if (address_cells < 1 || address_cells > 2 ||
	    size_cells < 1 || size_cells > 2)
		panic("unsupported %s address/size cell count", kind);
	address_bytes = address_cells * 4;
	size_bytes = size_cells * 4;
	entry_bytes = address_bytes + size_bytes;
	if (len == 0 || len % entry_bytes != 0)
		panic("invalid %s reg length: %u", kind, len);

	/* reg 可以包含多组 <起点, 长度>。 */
	for (u32 off = 0; off < len; off += entry_bytes) {
		u64 start, bytes;

		if (!fdt_read_cells(p + off, address_bytes,
				    address_cells, &start) ||
		    !fdt_read_cells(p + off + address_bytes, size_bytes,
				    size_cells, &bytes))
			panic("invalid %s reg cells", kind);
		if (bytes == 0 || start > ULLONG_MAX - bytes)
			panic("invalid %s range", kind);
		if (!(reserved ? memblock_reserve(&boot_memblock, start, bytes) :
				 memblock_add(&boot_memblock, start, bytes)))
			panic("boot memory table full while recording %s", kind);
		pr_info("%s: [0x%llx, 0x%llx), %llu bytes\n",
			kind, start, start + bytes, bytes);
	}
}

static void scan_fdt_property(const char *name, const void *value,
			     u32 len, unsigned int depth)
{
	/* 调试时展示属性的原始位置；这里解析平台标识、命令行、内存和 CPU。 */
	if (depth <= 1 || (depth == 2 && current_root_child_is_reserved))
		pr_debug("  FDT property: %s, value=%p, len=%u\n",
			name, value, len);

	if (depth == 1 && current_root_child_is_chosen) {
		if (strcmp(name, "bootargs") == 0)
			hwinfo_set_cmdline(&boot_hwinfo, value, len);
		else if (strcmp(name, "linux,initrd-start") == 0)
			has_initrd_start = fdt_read_addr_prop(value, len, &initrd_start);
		else if (strcmp(name, "linux,initrd-end") == 0)
			has_initrd_end = fdt_read_addr_prop(value, len, &initrd_end);
		return;
	}
	if (depth == 1 && current_root_child_is_cpus) {
		if (strcmp(name, "timebase-frequency") == 0) {
			if (!fdt_read_u32(value, len, &virt_boot.timebase_frequency) ||
			    !virt_boot.timebase_frequency)
				panic("invalid /cpus/timebase-frequency");
		} else if (strcmp(name, "#address-cells") == 0) {
			if (!fdt_read_u32(value, len, &cpus_address_cells) ||
			    cpus_address_cells < 1 || cpus_address_cells > 2)
				panic("invalid /cpus/#address-cells");
		}
		return;
	}
	if (depth == 2 && current_root_child_is_cpus) {
		if (strcmp(name, "device_type") == 0) {
			cpu_node.is_cpu = len == sizeof("cpu") &&
					  memcmp(value, "cpu", len) == 0;
		} else if (strcmp(name, "reg") == 0) {
			cpu_node.reg = value;
			cpu_node.reg_len = len;
		} else if (strcmp(name, "status") == 0) {
			cpu_node.available = fdt_status_available(value, len);
		}
		return;
	}
	if ((depth == 1 && current_root_child_is_memory) ||
	    (depth == 2 && current_root_child_is_reserved)) {
		if (strcmp(name, "reg") == 0) {
			memory_node.reg = value;
			memory_node.reg_len = len;
		} else if (strcmp(name, "size") == 0) {
			memory_node.has_size = true;
		} else if (strcmp(name, "status") == 0) {
			memory_node.available = fdt_status_available(value, len);
		}
		return;
	}
	if (depth == 1 && current_root_child_is_reserved) {
		if (strcmp(name, "#address-cells") == 0) {
			if (!fdt_read_u32(value, len, &reserved_address_cells))
				panic("invalid reserved-memory #address-cells");
		} else if (strcmp(name, "#size-cells") == 0) {
			if (!fdt_read_u32(value, len, &reserved_size_cells))
				panic("invalid reserved-memory #size-cells");
		} else if (strcmp(name, "ranges") == 0) {
			reserved_needs_translation = len != 0;
		} else if (strcmp(name, "status") == 0) {
			reserved_available = fdt_status_available(value, len);
		}
		return;
	}

	/* 根节点的 cell 数量决定其直接子节点的 reg 如何分组。 */
	if (depth != 0)
		return;
	if (strcmp(name, "model") == 0) {
		hwinfo_set_model(&boot_hwinfo, value, len);
	} else if (strcmp(name, "#address-cells") == 0) {
		if (!fdt_read_u32(value, len, &root_address_cells))
			panic("invalid root #address-cells");
	} else if (strcmp(name, "#size-cells") == 0) {
		if (!fdt_read_u32(value, len, &root_size_cells))
			panic("invalid root #size-cells");
	}
}

static void finish_fdt_node(unsigned int depth)
{
	if (depth == 2 && current_root_child_is_cpus && cpu_node.is_cpu) {
		u64 hw_id;

		if (!cpu_node.reg ||
		    cpu_node.reg_len != cpus_address_cells * 4 ||
		    !fdt_read_cells(cpu_node.reg, cpu_node.reg_len,
				    cpus_address_cells, &hw_id))
			panic("invalid /cpus/cpu reg");
		if (!hwinfo_add_cpu(&boot_hwinfo, hw_id, cpu_node.available,
				    hw_id == boot_hartid))
			panic("too many CPUs in FDT");
		return;
	}
	if (depth == 1 && current_root_child_is_reserved && reserved_available &&
	    reserved_needs_translation)
		panic("unsupported reserved-memory address translation");

	if (depth == 1 && current_root_child_is_memory && memory_node.available &&
	    memory_node.reg)
		add_reg_ranges(memory_node.reg, memory_node.reg_len,
			       root_address_cells, root_size_cells, false);
	if (depth != 2 || !current_root_child_is_reserved || !reserved_available ||
	    !memory_node.available)
		return;

	/* 属性顺序任意。同一节点同时有 reg 和 size 时，以 reg 为准。 */
	if (memory_node.reg)
		add_reg_ranges(memory_node.reg, memory_node.reg_len,
			       reserved_address_cells, reserved_size_cells, true);
	else if (memory_node.has_size)
		panic("unsupported dynamic /reserved-memory/%s (size without reg)",
		      memory_node.name);
	else
		panic("missing reg or size in /reserved-memory/%s", memory_node.name);
}

static void reserve_fdt_range(u64 address, u64 size)
{
	if (!memblock_reserve(&boot_memblock, address, size))
		panic("boot memory table full while recording FDT reservations");
	pr_info("FDT reserved: [0x%llx, 0x%llx)\n",
		address, address + size);
}

void riscv_boot_kernel(unsigned long hartid, unsigned long dtb_pa,
		       unsigned long kernel_start, unsigned long kernel_end)
{
	static const char greeting[] = "Hello from Minux!\n";
	struct memblock_region early_mmio[HW_MAX_DEVICES + 1];
	size_t nr_early_mmio = 0;
	u32 dtb_size;

	/* 尽早安装 trap 入口，使后续启动故障可以报告现场。 */
	trap_init();
	early_console_write(greeting, sizeof(greeting) - 1);
	pr_info("boot hart: %lu\n", hartid);
	if (!fdt_check_header((const void *)dtb_pa, &dtb_size))
		panic("invalid FDT header at %p", (const void *)dtb_pa);
	if (kernel_end <= kernel_start || dtb_pa > ULONG_MAX - dtb_size)
		panic("invalid kernel or DTB address range");
	pr_debug("FDT: address=%p, size=%u bytes\n",
		(const void *)dtb_pa, dtb_size);
	pr_info("kernel image: [0x%lx, 0x%lx)\n",
		kernel_start, kernel_end);
	pr_info("DTB storage: [0x%lx, 0x%lx)\n",
		dtb_pa, dtb_pa + dtb_size);

	boot_hartid = hartid;
	hwinfo_init(&boot_hwinfo, HW_FW_FDT);
	boot_hwinfo.kernel = (struct hw_mem_range){ kernel_start, kernel_end };
	boot_hwinfo.firmware_blob = (struct hw_mem_range){ dtb_pa, dtb_pa + dtb_size };

	/* 先登记内核镜像和 DTB 本身占用的物理地址。 */
	if (!memblock_reserve(&boot_memblock, kernel_start, kernel_end - kernel_start) ||
	    !memblock_reserve(&boot_memblock, dtb_pa, dtb_size))
		panic("cannot reserve kernel or DTB in boot memory table");

	/* 遍历设备树节点：memory/reserved-memory、/chosen 与 /cpus。 */
	if (!fdt_walk((const void *)dtb_pa, scan_fdt_node, scan_fdt_property,
		      finish_fdt_node))
		panic("invalid FDT structure");
	if (!memblock_memory_pages(&boot_memblock))
		panic("no full physical RAM pages in FDT");
	if (!virt_boot.timebase_frequency)
		panic("no /cpus/timebase-frequency in FDT");
	if (!boot_hwinfo.nr_cpus || boot_hwinfo.boot_cpu == HW_CPU_INVALID)
		panic("boot hart %lu not found in FDT /cpus", hartid);
	if (has_initrd_start && has_initrd_end && initrd_start < initrd_end) {
		boot_hwinfo.initramfs = (struct hw_mem_range){ initrd_start, initrd_end };
		if (!memblock_reserve(&boot_memblock, initrd_start,
				      initrd_end - initrd_start))
			panic("cannot reserve FDT initrd in boot memory table");
	}
	pr_debug("FDT root: #address-cells=%u, #size-cells=%u\n",
		root_address_cells, root_size_cells);

	/* DTB 头部还指向一张独立的内存保留表，把其中的范围也登记进去。 */
	if (!fdt_walk_reservations((const void *)dtb_pa,
				   reserve_fdt_range))
		panic("invalid FDT memory reservation block");

	/* 用完 DTB 后，在交给 buddy 前收集早期 MMIO 并建立启动页表。 */
	virt_probe_devices((const void *)dtb_pa, hartid, &boot_hwinfo, &virt_boot.plic);
	early_mmio[nr_early_mmio++] = (struct memblock_region){
		virt_boot.plic.base, virt_boot.plic.base + virt_boot.plic.size
	};
	if (!hwinfo_collect_early_mmio(&boot_hwinfo, early_mmio,
				       sizeof(early_mmio) / sizeof(early_mmio[0]),
				       &nr_early_mmio))
		panic("too many early MMIO regions for paging_init");
	paging_init(&boot_memblock, early_mmio, nr_early_mmio, start_kernel);
}
