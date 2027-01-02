#include <minux/buddy.h>
#include <minux/block.h>
#include <minux/fs.h>
#include <minux/elf.h>
#include <minux/hwinfo.h>
#include <minux/init.h>
#include <minux/irq.h>
#include <minux/memblock.h>
#include <minux/mxfs.h>
#include <minux/netdevice.h>
#include <minux/page.h>
#include <minux/panic.h>
#include <minux/printk.h>
#include <minux/selftest.h>
#include <minux/slab.h>
#include <minux/task.h>

struct block_device *boot_disk;

static bool log_free_range(u64 start_pfn, u64 end_pfn, void *data)
{
	(void)data;
	pr_debug("free RAM: [0x%llx, 0x%llx)\n",
		 start_pfn * PAGE_SIZE, end_pfn * PAGE_SIZE);
	return true;
}

void kernel_init_memory(void)
{
	u64 ram_pages = memblock_memory_pages(&boot_memblock);
	u64 nr_free_pages;

#ifdef CONFIG_SELFTEST
	selftest_before_memory();
#endif
	if (!buddy_init(&boot_memblock))
		panic("cannot initialize buddy allocator");
	slab_init();
	memblock_for_each_free_range(&boot_memblock, log_free_range, NULL);
	nr_free_pages = buddy_free_pages();
	pr_info("memory: %llu RAM pages, %llu reserved, %llu free\n",
		ram_pages, ram_pages - nr_free_pages, nr_free_pages);
#ifdef CONFIG_SELFTEST
	selftest_after_memory();
#endif
}

void kernel_init_tasks(void)
{
	int err;

	task_init();
	err = net_init();
	if (err)
		panic("cannot initialize network: %d", err);
}

void kernel_init_rootfs(void)
{
	int err;

	boot_disk = platform_probe_boot_disk();
	err = rootfs_init();
	if (err)
		panic("cannot initialize root filesystem: %d", err);
	if (!boot_disk) {
#if defined(__riscv) && !defined(CONFIG_SELFTEST)
		pr_info("vfs: no disk; /disk is volatile ramfs\n");
#endif
		return;
	}
	err = mxfs_probe(boot_disk);
#ifndef CONFIG_SELFTEST
	/* 自测的第二个 ramfs 和按编号操作的旧用例需独占各自的挂载点与设备。 */
	struct path mountpoint;

	if (!err)
		err = path_walk(&vfs_root, &vfs_root, "/disk", 0, &mountpoint);
	if (!err)
		err = mxfs_mount(boot_disk, &mountpoint);
	if (err)
		pr_warn("vfs: MXFS not mounted (%d); /disk is volatile ramfs\n", err);
	else
		pr_info("vfs: mounted MXFS on /disk (read-write)\n");
#endif
}

void kernel_init_irqs(void)
{
	platform_init_irqs();
	arch_local_irq_enable();
}

void kernel_start_network(void)
{
	/* 创建收包线程和首次派发之间保持关中断，先建立可阻塞的 idle 路径。 */
	unsigned long flags = arch_local_irq_save();
	int err = net_start();

	if (err)
		panic("cannot start network worker: %d", err);
	task_idle_once();
	arch_local_irq_restore(flags);
}

void kernel_start_init(void)
{
	unsigned long flags = arch_local_irq_save();
	int err = start_init_process();

	if (err)
		panic("cannot start /init: %d", err);
	task_idle_once();
	arch_local_irq_restore(flags);
}

void start_kernel(void)
{
	pr_info("Minux: start_kernel\n");
	hwinfo_dump(&boot_hwinfo);

#ifdef CONFIG_SELFTEST
	run_selftests();
#else
	kernel_init_tasks();
	kernel_init_rootfs();
	kernel_init_irqs();
	kernel_start_network();
	kernel_start_init();

	for (;;)
		task_idle_once();
#endif
}
