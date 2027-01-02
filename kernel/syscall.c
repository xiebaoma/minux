#include <minux/errno.h>
#include <minux/irq.h>
#include <minux/fs.h>
#include <minux/mm.h>
#include <minux/mman.h>
#include <minux/printk.h>
#include <minux/reboot.h>
#include <minux/resource.h>
#include <minux/signal.h>
#include <minux/syscall.h>
#include <minux/task.h>
#include <minux/tty.h>
#include <minux/uaccess.h>

long sys_getpid(void)
{
	return task_current()->pid;
}

static void prepare_shutdown(const char *message)
{
	int err;

	arch_local_irq_save();
	vfs_shutdown_begin();
	task_shutdown_files();
	err = vfs_sync_all();
	tty_flush_output();
	if (err)
		pr_emerg("Filesystem sync failed (%d), data loss possible\n", err);
	pr_emerg("Minux: %s\n", message);
}

long sys_reboot(int magic1, int magic2, unsigned int cmd, uintptr_t arg)
{
	(void)arg;
	if ((unsigned int)magic1 != LINUX_REBOOT_MAGIC1)
		return -EINVAL;
	if ((unsigned int)magic2 != LINUX_REBOOT_MAGIC2 &&
	    (unsigned int)magic2 != LINUX_REBOOT_MAGIC2A &&
	    (unsigned int)magic2 != LINUX_REBOOT_MAGIC2B &&
	    (unsigned int)magic2 != LINUX_REBOOT_MAGIC2C)
		return -EINVAL;

	switch (cmd) {
	case LINUX_REBOOT_CMD_POWER_OFF: {
		int err = machine_prepare_power_off();

		if (err)
			return err;
		prepare_shutdown("power off");
		machine_power_off();
	}
	case LINUX_REBOOT_CMD_RESTART:
		prepare_shutdown("reboot");
		machine_restart();
	case LINUX_REBOOT_CMD_HALT:
		prepare_shutdown("system halted");
		machine_halt();
	default:
		return -EINVAL;
	}
}

long sys_setpgid(int pid, int pgid)
{
	return task_setpgid(pid, pgid);
}

long sys_getpgid(int pid)
{
	return task_getpgid(pid);
}

long sys_getrusage(int who, uintptr_t ru)
{
	struct minux_rusage usage;
	size_t size = LINUX_RUSAGE_SIZE;

	if (who >= MINUX_RUSAGE_BASE + RUSAGE_CHILDREN &&
	    who <= MINUX_RUSAGE_BASE + RUSAGE_THREAD) {
		who -= MINUX_RUSAGE_BASE;
		size = sizeof(usage);
	}
	int err = task_getrusage(task_current(), who, &usage);
	if (err)
		return err;
	return copy_to_user_exact(ru, &usage, size);
}

void sys_exit(int code)
{
	pr_debug("user task %d: exit %d\n", task_current()->pid, code & 0xff);
	task_exit_current((code & 0xff) << 8);
}

long sys_clone(unsigned long flags, uintptr_t stack, const struct pt_regs *regs)
{
	if (flags != SIGCHLD || stack)
		return -EINVAL;
	return task_fork(regs);
}

long sys_wait4(int pid, uintptr_t status_addr, int options, uintptr_t rusage_addr)
{
	struct minux_rusage usage;
	int status, child_pid;
	size_t size = options & MINUX_WAIT_RUSAGE ? sizeof(usage) : LINUX_RUSAGE_SIZE;

	if (options & ~(WNOHANG | MINUX_WAIT_RUSAGE))
		return -EINVAL;
	child_pid = task_wait_child(pid, options & WNOHANG, &status, rusage_addr ? &usage : NULL);
	if (child_pid <= 0)
		return child_pid;
	if (status_addr && copy_to_user(status_addr, &status, sizeof(status)))
		return -EFAULT;
	if (rusage_addr && copy_to_user_exact(rusage_addr, &usage, size))
		return -EFAULT;
	return child_pid;
}

long sys_mmap(uintptr_t addr, size_t len, int prot, int flags, int fd, long offset)
{
	unsigned int vm_flags = 0;
	uintptr_t mapped;
	int err;

	if (!len || flags != (MAP_PRIVATE | MAP_ANONYMOUS) || fd != -1 || offset)
		return -EINVAL;
	if (!prot || (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) ||
	    ((prot & PROT_WRITE) && !(prot & PROT_READ)))
		return -EINVAL;
	if (prot & PROT_READ)
		vm_flags |= VM_READ;
	if (prot & PROT_WRITE)
		vm_flags |= VM_WRITE;
	if (prot & PROT_EXEC)
		vm_flags |= VM_EXEC;
	mapped = mm_mmap_anon(task_current()->mm, addr, len, vm_flags, &err);
	return err ? err : (long)mapped;
}

long sys_munmap(uintptr_t addr, size_t len)
{
	return mm_munmap(task_current()->mm, addr, len);
}
