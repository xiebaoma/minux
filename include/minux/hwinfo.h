/*
 * 跨架构统一硬件信息抽象层。
 *
 * 各架构早期启动代码负责解析各自的固件描述（RISC-V 的 FDT、x86-64 的
 * UEFI 内存图与 ACPI 表等），将通用内核和跨架构子系统消费的硬件信息填充到
 * 全局 boot_hwinfo（配合 boot_memblock 描述物理内存与保留区）。
 *
 * 约定：
 * - boot_hwinfo 位于内核 BSS，在进入通用 start_kernel 前填充完毕。
 * - 字段仅保存数值、定长字符串与物理区间，不保存指向 DTB 或固件内存的裸指针。
 * - 架构私有控制器细节（如 PLIC 上下文、LAPIC/IOAPIC 覆盖表等）不进入此结构。
 */
#ifndef _MINUX_HWINFO_H
#define _MINUX_HWINFO_H

#include <minux/memblock.h>
#include <minux/types.h>

#define HW_MODEL_MAX     64
#define HW_CMDLINE_MAX   256
#define HW_MAX_CPUS      32
#define HW_MAX_DEVICES   32
#define HW_DEV_MAX_RES   4
#define HW_DEV_NAME_MAX  32
#define HW_COMPAT_MAX    48
#define HW_MAX_PCI_HOSTS 4

#define HW_CPU_INVALID   (~0U)

enum hw_firmware_type {
	HW_FW_UNKNOWN = 0,
	HW_FW_FDT,       /* RISC-V / ARM 等设备树平台 */
	HW_FW_UEFI_ACPI, /* x86-64 UEFI + ACPI 平台 */
};

enum hw_resource_type {
	HW_RES_NONE = 0,
	HW_RES_MMIO,     /* 物理 MMIO 区间 [start, start + size) */
	HW_RES_PIO,      /* x86 I/O 端口区间 [start, start + size) */
	HW_RES_IRQ,      /* 中断号（start 为 IRQ 编号，size 通常为 1） */
};

#define HW_IRQ_FLAG_EDGE      (1U << 0)
#define HW_IRQ_FLAG_LEVEL     (1U << 1)
#define HW_IRQ_FLAG_ACTIVE_LO (1U << 2)

struct hw_resource {
	enum hw_resource_type type;
	u64 start;
	u64 size;
	u32 flags;
};

struct hw_mem_range {
	u64 start;
	u64 end; /* [start, end)；未设置时 start == end == 0 */
};

struct hw_cpu_info {
	u32 logical_id; /* 0-based 逻辑核编号 */
	u64 hw_id;      /* RISC-V hartid / x86 APIC ID */
	bool enabled;
};

enum hw_console_type {
	HW_CONSOLE_NONE = 0,
	HW_CONSOLE_NS16550,
};

struct hw_console_info {
	enum hw_console_type type;
	struct hw_resource regs; /* HW_RES_MMIO (RISC-V) 或 HW_RES_PIO (x86 COM1) */
	struct hw_resource irq;  /* HW_RES_IRQ，未配置中断时 type == HW_RES_NONE */
	u32 clock_hz;            /* UART 基准时钟频率，未知时为 0 */
	u8 reg_shift;            /* 寄存器偏移步长 (1 << reg_shift 字节) */
	u8 reg_width;            /* 单寄存器访问宽度（字节，默认 1） */
};

enum hw_device_kind {
	HW_DEV_UNKNOWN = 0,
	HW_DEV_UART,
	HW_DEV_VIRTIO_MMIO,
	HW_DEV_RTC,
};

struct hw_device_info {
	enum hw_device_kind kind;
	char name[HW_DEV_NAME_MAX];
	char compatible[HW_COMPAT_MAX];
	struct hw_resource res[HW_DEV_MAX_RES];
	u32 nr_res;
	bool early_map; /* 启动分页阶段是否需要预映射其 MMIO 资源 */
};

enum hw_pci_access_type {
	HW_PCI_ACCESS_NONE = 0,
	HW_PCI_ACCESS_ECAM,   /* FDT pci-host-ecam-generic / ACPI MCFG */
	HW_PCI_ACCESS_LEGACY, /* x86 传统端口 0xCF8 / 0xCFC 兜底 */
};

struct hw_pci_host {
	enum hw_pci_access_type access;
	u16 segment;
	u8 bus_start;
	u8 bus_end;
	u64 ecam_base; /* bus_start 对应的 ECAM 物理基地址 */
	u64 ecam_size; /* ECAM 物理窗口长度 */
};

struct hw_info {
	enum hw_firmware_type fw_type;
	char model[HW_MODEL_MAX];
	char cmdline[HW_CMDLINE_MAX];

	struct hw_mem_range kernel;
	struct hw_mem_range firmware_blob;
	struct hw_mem_range initramfs;

	u32 boot_cpu;
	u32 nr_cpus;
	struct hw_cpu_info cpus[HW_MAX_CPUS];

	struct hw_console_info console;

	u32 nr_devices;
	struct hw_device_info devices[HW_MAX_DEVICES];

	u32 nr_pci_hosts;
	struct hw_pci_host pci_hosts[HW_MAX_PCI_HOSTS];
};

extern struct hw_info boot_hwinfo;

void hwinfo_init(struct hw_info *info, enum hw_firmware_type fw_type);
void hwinfo_set_model(struct hw_info *info, const char *model, size_t len);
void hwinfo_set_cmdline(struct hw_info *info, const char *cmdline, size_t len);

const char *hwinfo_cmdline(const struct hw_info *info);
bool hwinfo_cmdline_has(const struct hw_info *info, const char *token);
bool hwinfo_cmdline_get(const struct hw_info *info, const char *key,
			char *buf, size_t buf_size);

bool hwinfo_add_cpu(struct hw_info *info, u64 hw_id, bool enabled, bool is_boot);
struct hw_device_info *hwinfo_add_device(struct hw_info *info,
					 enum hw_device_kind kind,
					 const char *name,
					 const char *compatible,
					 bool early_map);
bool hwinfo_device_add_resource(struct hw_device_info *dev,
				enum hw_resource_type type,
				u64 start, u64 size, u32 flags);
const struct hw_resource *hwinfo_device_get_resource(const struct hw_device_info *dev,
						     enum hw_resource_type type,
						     unsigned int index);
const struct hw_device_info *hwinfo_find_device(const struct hw_info *info,
						enum hw_device_kind kind,
						unsigned int index);
bool hwinfo_add_pci_host(struct hw_info *info, const struct hw_pci_host *host);

/*
 * 收集所有标记了 early_map 的平台设备 MMIO 区间，追加到 out[*nr_out .. max_regions)。
 * 重复区间自动跳过；容量不足时返回 false。
 */
bool hwinfo_collect_early_mmio(const struct hw_info *info,
			       struct memblock_region *out,
			       size_t max_regions, size_t *nr_out);

const char *hwinfo_fw_name(enum hw_firmware_type fw_type);
const char *hwinfo_console_name(enum hw_console_type type);
void hwinfo_dump(const struct hw_info *info);

#endif /* _MINUX_HWINFO_H */
