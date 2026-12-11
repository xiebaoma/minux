/* QEMU virt 单 hart 平台的 RISC-V 私有启动资源。 */
#ifndef _ASM_RISCV_VIRT_H
#define _ASM_RISCV_VIRT_H

#include <minux/types.h>

struct hw_info;

struct riscv_plic_info {
	uintptr_t base;   /* PLIC 寄存器的物理起始地址 */
	size_t size;      /* PLIC 占用的地址范围 */
	u32 ndev;         /* PLIC 支持的设备中断号上限 */
	u32 s_context;    /* 当前 CPU 的 S 模式 PLIC 上下文编号 */
	u32 phandle;      /* FDT 中 PLIC 节点的 phandle */
};

/*
 * 仅保留 RISC-V 架构私有启动信息；跨架构硬件信息位于全局 boot_hwinfo。
 * 分页前填写，分页后通过高地址访问，字段只保存数值和物理地址。
 */
struct virt_boot_info {
	struct riscv_plic_info plic;
	u32 timebase_frequency;
};
extern struct virt_boot_info virt_boot;

void virt_probe_devices(const void *dtb, unsigned long hartid,
			struct hw_info *hw, struct riscv_plic_info *plic);
bool virt_handle_irq(u32 irq);

#endif
