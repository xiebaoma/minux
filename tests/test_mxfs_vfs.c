#include <minux/block.h>
#include <minux/elf.h>
#include <minux/fs.h>
#include <minux/irq.h>
#include <minux/mxfs.h>
#include <minux/printk.h>
#include <minux/task.h>
#include "test.h"

struct result {
	int pid, status;
};

static void observe_exit(int pid, int status, void *arg)
{
	struct result *result = arg;

	if (pid == result->pid)
		result->status = status;
}

/* 专项内核不安装第二个 ramfs，真实用户进程通过系统调用访问独立测试盘。 */
static void run_vfs(const char *mode)
{
	struct path disk;
	struct result result = { .status = -1 };
	const char *argv[] = { "/test/mxfs", mode, NULL };
	const char *envp[] = { NULL };
	int err = path_walk(&vfs_root, &vfs_root, "/disk", 0, &disk);

	if (!err)
		err = mxfs_mount(boot_disk, &disk);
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
