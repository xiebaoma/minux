#ifndef _MINUX_INIT_H
#define _MINUX_INIT_H

#include <minux/compiler.h>

struct block_device;

/* 分页后探测启动盘，未找到可用磁盘时返回 NULL。 */
struct block_device *platform_probe_boot_disk(void);
/* 准备设备和时钟中断源。调用者随后打开本地总中断。 */
void platform_init_irqs(void);

/* 各架构在映射好可分配 RAM、保留好启动内存后调用一次，初始化 buddy 和 slab。 */
void kernel_init_memory(void);

/* 通用启动阶段，供正式内核及启动自测共用。 */
void kernel_init_tasks(void);
void kernel_init_rootfs(void);
void kernel_init_irqs(void);
void kernel_start_network(void);
void kernel_start_init(void);

/*
 * 各架构完成 kernel_init_memory() 并填充 boot_hwinfo 后进入公共启动流程。
 * 此时内核栈、早期控制台与异常入口已就绪，本地总中断关闭。
 */
void start_kernel(void) __noreturn;

#endif
