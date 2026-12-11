#include <minux/buddy.h>
#include <minux/block.h>
#include <minux/fs.h>
#include <minux/elf.h>
#include <minux/hwinfo.h>
#include <minux/init.h>
#include <minux/irq.h>
#include <minux/memblock.h>
#include <minux/netdevice.h>
#include <minux/page.h>
#include <minux/panic.h>
#include <minux/printk.h>
#include <minux/reboot.h>
#include <minux/selftest.h>
#include <minux/slab.h>
#include <minux/task.h>
#include <minux/timer.h>

struct block_device *boot_disk;

static bool log_free_range(u64 start_pfn, u64 end_pfn, void *data)
{
	(void)data;
	pr_debug("free RAM: [0x%llx, 0x%llx)\n",
		 start_pfn * PAGE_SIZE, end_pfn * PAGE_SIZE);
	return true;
}

void start_kernel(void)
{
	u64 ram_pages = memblock_memory_pages(&boot_memblock);
	u64 nr_free_pages;
	int err;

	selftest_parse_bootargs();
	hwinfo_dump(&boot_hwinfo);
	selftest_report_boot_reservations();
	if (!buddy_init(&boot_memblock))
		panic("cannot initialize buddy allocator");
	slab_init();
	task_init();
	err = loopback_init();
	if (err)
		panic("cannot initialize loopback: %d", err);
	memblock_for_each_free_range(&boot_memblock, log_free_range, NULL);
	nr_free_pages = buddy_free_pages();
	pr_info("memory: %llu RAM pages, %llu reserved, %llu free\n",
		ram_pages, ram_pages - nr_free_pages, nr_free_pages);

	/* 只在 `make test` 构建时有效，普通构建下是空函数 */
	run_selftests();
	boot_disk = platform_probe_boot_disk();
	err = rootfs_init(boot_disk);
	if (err)
		panic("cannot initialize root filesystem: %d", err);
	run_rootfs_selftests();

	platform_init_irqs();
	arch_local_irq_enable();
	run_runtime_selftests();
	/* 创建收包线程和首次派发之间保持关中断，先建立可阻塞的 idle 路径。 */
	unsigned long flags = arch_local_irq_save();
	err = net_start();
	if (err)
		panic("cannot start network worker: %d", err);
	task_idle_once();
	arch_local_irq_restore(flags);
	run_network_selftests();

	flags = arch_local_irq_save();
#ifdef CONFIG_SELFTEST
	/* 串口回归的计时窗口从 /init 启动开始。 */
	unsigned long shell_start = timer_ticks();
#endif
	err = start_init_process();

	if (err)
		panic("cannot start /init: %d", err);
	task_idle_once();
	arch_local_irq_restore(flags);

#ifdef CONFIG_SELFTEST
	bool persistence_shell = selftest_ext2_shell_mode();
	bool reported_tick = false;

	for (;;) {
		unsigned long current;

		task_idle_once();
		if (persistence_shell && !task_has_user_tasks()) {
			struct vfsmount *mnt = vfs_root.mnt;

			vfs_set_root(NULL);
			vfs_umount_tree(mnt);
			machine_power_off();
		}
		current = timer_ticks() - shell_start;
		if (!reported_tick && current >= TIMER_HZ) {
			pr_info("timer: %u ticks\n", TIMER_HZ);
			reported_tick = true;
		}
		/* 保留第二次定时器检查，让完整的串口脚本先执行到 shell 退出。 */
		if (current >= 2 * TIMER_HZ && !task_has_user_tasks()) {
			pr_info("timer: %lu ticks\n", current);
			machine_power_off();
		}
		if (current >= 15 * TIMER_HZ)
			machine_power_off();
	}
#else
	for (;;)
		task_idle_once();
#endif
}
