#include <minux/console.h>
#include <minux/errno.h>
#include <minux/fcntl.h>
#include <minux/fs.h>
#include <minux/ioctl.h>
#include <minux/irq.h>
#include <minux/poll.h>
#include <minux/task.h>
#include <minux/tty.h>
#include <minux/uaccess.h>

static ssize_t console_read(struct file *file, uintptr_t addr, size_t count)
{
	return tty_read(addr, count, file->flags & O_NONBLOCK);
}

static ssize_t console_write(struct file *file, uintptr_t addr, size_t count)
{
	return tty_write(addr, count, file->flags & O_NONBLOCK);
}

static unsigned int console_poll(struct file *file, struct poll_table *table)
{
	unsigned int events = 0;

	if (file->access != O_WRONLY && tty_readable(table))
		events |= POLLIN | POLLRDNORM;
	if (file->access != O_RDONLY && tty_writable(table))
		events |= POLLOUT | POLLWRNORM;
	return events;
}

static long console_ioctl(struct file *file, unsigned int cmd, uintptr_t arg)
{
	unsigned int mode;
	int pgrp;

	(void)file;
	switch (cmd) {
	case TIOCGPGRP:
		pgrp = tty_get_fg_pgrp();
		return copy_to_user_exact(arg, &pgrp, sizeof(pgrp));
	case TIOCSPGRP: {
		if (copy_from_user(&pgrp, arg, sizeof(pgrp)))
			return -EFAULT;
		if (pgrp <= 0)
			return -EINVAL;
		unsigned long irq = arch_local_irq_save();
		bool exists = task_pgid_exists(pgrp);
		if (exists)
			tty_set_fg_pgrp(pgrp);
		arch_local_irq_restore(irq);
		return exists ? 0 : -ESRCH;
	}
	case TIOCGMODE:
		mode = tty_get_mode();
		return copy_to_user_exact(arg, &mode, sizeof(mode));
	case TIOCSMODE:
		if (copy_from_user(&mode, arg, sizeof(mode)))
			return -EFAULT;
		return tty_set_mode(mode);
	case TIOCGWINSZ: {
		struct winsize size = { .ws_row = 24, .ws_col = 80 };

		return copy_to_user_exact(arg, &size, sizeof(size));
	}
	default:
		return -ENOTTY;
	}
}

/* 无重定位 PIE 在运行时填充函数表。重挂根文件系统时保留 TTY 状态。 */
const struct stream_operations *console_get_operations(void)
{
	static struct stream_operations ops;
	unsigned long irq = arch_local_irq_save();

	if (!ops.read) {
		tty_init();
		ops.read = console_read;
		ops.write = console_write;
		ops.poll = console_poll;
		ops.ioctl = console_ioctl;
	}
	arch_local_irq_restore(irq);
	return &ops;
}
