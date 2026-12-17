#ifndef _MINUX_INIT_H
#define _MINUX_INIT_H

#include <minux/compiler.h>

struct block_device;

/* 分页后探测启动盘，未找到可用磁盘时返回 NULL。 */
struct block_device *platform_probe_boot_disk(void);
/* 准备设备和时钟中断源。调用者随后打开本地总中断。 */
void platform_init_irqs(void);

/* 通用启动阶段，供正式内核及启动自测共用。 */
void kernel_init_memory(void);
void kernel_init_tasks(void);
void kernel_init_rootfs(void);
void kernel_init_irqs(void);
void kernel_start_network(void);
void kernel_start_init(void);

/*
 * 各架构进入公共内核的唯一入口。
 * 调用前完成启动页表和内核栈、早期控制台与异常入口，填充 boot_memblock
 * 和 boot_hwinfo，确保可分配 RAM 已映射、启动内存已保留，本地总中断关闭。
 */
void start_kernel(void) __noreturn;

#endif
