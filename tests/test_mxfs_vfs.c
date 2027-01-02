#include <minux/block.h>
#include <minux/elf.h>
#include <minux/errno.h>
#include <minux/fs.h>
#include <minux/irq.h>
#include <minux/mxfs.h>
#include <minux/printk.h>
#include <minux/task.h>
#include "test.h"

struct result {
	int pid, status;
};

static struct {
	struct block_device dev;
	unsigned int flushes, fail_at;
} proxy_disk;

static int proxy_read(struct block_device *dev, u64 sector, void *dst)
{
	(void)dev;
	return blk_read(boot_disk, sector, 1, dst);
}

static int proxy_write(struct block_device *dev, u64 sector, const void *src)
{
	(void)dev;
	return blk_write(boot_disk, sector, 1, src);
}

static int proxy_flush(struct block_device *dev)
{
	(void)dev;
	if (++proxy_disk.flushes == proxy_disk.fail_at)
		return -EIO;
	return blk_flush(boot_disk);
}

static void observe_exit(int pid, int status, void *arg)
{
	struct result *result = arg;

	if (pid == result->pid)
		result->status = status;
}

/* 专项内核不安装第二个 ramfs，真实用户进程通过系统调用访问独立测试盘。 */
static void run_vfs_dev(struct block_device *dev, const char *mode)
{
	struct path disk;
	struct result result = { .status = -1 };
	const char *argv[] = { "/test/mxfs", mode, NULL };
	const char *envp[] = { NULL };
	int err = path_walk(&vfs_root, &vfs_root, "/disk", 0, &disk);

	if (!err)
		err = mxfs_mount(dev, &disk);
	check(!err, "mount private persistence disk");
	if (err)
		return;
	unsigned long irq = arch_local_irq_save();

	task_set_user_exit_observer(observe_exit, &result);
	err = start_user_process(argv[0], argv, envp, "/dev/console", &result.pid);
	while (!err && task_has_user_tasks())
		task_idle_once();
	task_set_user_exit_observer(NULL, NULL);
	arch_local_irq_restore(irq);
	if (err || result.status)
		pr_err("MXFS userspace %s: start=%d status=%d\n", mode, err, result.status);
	check(!err && !result.status, "user namespace, offsets, append and directory cookies");
}

static void run_vfs(const char *mode)
{
	run_vfs_dev(boot_disk, mode);
}

void test_mxfs_vfs_write(void)
{
	run_vfs("write");
}

void test_mxfs_vfs_readback(void)
{
	run_vfs("readback");
}

void test_mxfs_lifecycle(void)
{
	run_vfs("lifecycle");
}

void test_mxfs_shutdown(void)
{
	run_vfs("shutdown");
	check(false, "userspace should have powered off with an unlinked file open");
}

void test_mxfs_persist_boot1(void)
{
	run_vfs("persist-boot1");
	check(false, "persist-boot1 should power off through kernel shutdown flow");
}

void test_mxfs_persist_boot2(void)
{
	run_vfs("persist-boot2");
	check(false, "persist-boot2 should power off through kernel shutdown flow");
}

static void run_final_flush_fail(const char *mode)
{
	check(boot_disk != NULL, "boot_disk available for final flush test");
	if (!boot_disk)
		return;
	proxy_disk.dev = (struct block_device){
		.sectors = boot_disk->sectors,
		.read_sector = proxy_read,
		.write_sector = proxy_write,
		.flush = proxy_flush,
	};
	mutex_init(&proxy_disk.dev.lock);
	proxy_disk.flushes = 0;
	/* 空文件创建共执行 5 次运行期 Flush（inode 位图、子 inode、块位图、目录块、根 inode）；
	 * 第 6 次 Flush 恰好是 prepare_shutdown() -> vfs_sync_all() 的最终同步。 */
	proxy_disk.fail_at = 6;
	run_vfs_dev(&proxy_disk.dev, mode);
	check(false, "final flush failure should still complete shutdown/reboot");
}

void test_mxfs_shutdown_flush_fail(void)
{
	run_final_flush_fail("sync-poweroff");
}

void test_mxfs_reboot_flush_fail(void)
{
	run_final_flush_fail("sync-reboot");
}
