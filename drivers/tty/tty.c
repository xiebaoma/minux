#include <minux/errno.h>
#include <minux/ioctl.h>
#include <minux/irq.h>
#include <minux/poll.h>
#include <minux/signal.h>
#include <minux/task.h>
#include <minux/tty.h>
#include <minux/uaccess.h>
#include <minux/wait.h>

#define TTY_BUF_SIZE 512U
#define TTY_INTR 3
#define TTY_EOF  4

/* 单核，关中断保护输入环。[head, committed) 可读，后面是未提交的行。 */
static u8 input[TTY_BUF_SIZE];
static size_t head, committed, tail;
static struct wait_queue readers;
static unsigned int mode = MINUX_TTY_CANONICAL;
static int raw_owner_pid, fg_pgrp;

void tty_init(void)
{
	init_wait_queue(&readers);
}

void tty_set_fg_pgrp(int pgid)
{
	unsigned long irq = arch_local_irq_save();
	fg_pgrp = pgid;
	arch_local_irq_restore(irq);
}

int tty_get_fg_pgrp(void)
{
	return fg_pgrp;
}

unsigned int tty_get_mode(void)
{
	return mode;
}

void tty_receive_char(u8 ch)
{
	bool canonical = mode == MINUX_TTY_CANONICAL;

	if (ch == TTY_INTR && mode != MINUX_TTY_RAW_NOISIG) {
		head = committed = tail;
		if (canonical)
			tty_echo("^C\n", 3);
		if (fg_pgrp > 0)
			signal_send_pgid(fg_pgrp, SIGINT);
		return;
	}
	if (canonical && (ch == '\b' || ch == 0x7f)) {
		if (tail != committed) {
			do {
				tail--;
			} while (tail != committed && (input[tail % TTY_BUF_SIZE] & 0xc0) == 0x80);
			tty_echo("\b \b", 3);
		}
		return;
	}
	if (canonical && ch == '\r')
		ch = '\n';
	bool submit = !canonical || ch == '\n' || ch == TTY_EOF;
	/* 规范模式下始终留一个位置给换行或 Ctrl-D。 */
	if (tail - head >= (submit ? TTY_BUF_SIZE : TTY_BUF_SIZE - 1))
		return;
	input[tail++ % TTY_BUF_SIZE] = ch;
	if (canonical && ch != TTY_EOF)
		tty_echo((const char *)&ch, 1);
	if (submit) {
		committed = tail;
		wake_up_all(&readers);
	}
}

int tty_set_mode(unsigned int next)
{
	int pid = task_current()->pid;
	int err = 0;

	if (next != MINUX_TTY_CANONICAL && next != MINUX_TTY_RAW &&
	    next != MINUX_TTY_RAW_NOISIG)
		return -EINVAL;
	unsigned long irq = arch_local_irq_save();
	if (next != MINUX_TTY_CANONICAL && pid <= 0) {
		err = -EPERM;
	} else if (raw_owner_pid && raw_owner_pid != pid) {
		err = -EBUSY;
	} else if (mode != next) {
		unsigned int old = mode;
		mode = next;
		raw_owner_pid = next == MINUX_TTY_CANONICAL ? 0 : pid;
		if (old == MINUX_TTY_RAW || next == MINUX_TTY_RAW) {
			head = committed = tail;
		} else if (next == MINUX_TTY_CANONICAL) {
			/* 提示符后预先输入的字节可能属于下一条命令，按新规程原地重放。 */
			size_t end = tail;
			committed = tail = head;
			for (size_t i = head; i != end; i++)
				tty_receive_char(input[i % TTY_BUF_SIZE]);
		} else {
			committed = tail;
		}
		wake_up_all(&readers);
	}
	arch_local_irq_restore(irq);
	return err;
}

void tty_task_exit(struct task_struct *task)
{
	unsigned long irq = arch_local_irq_save();

	if (raw_owner_pid && raw_owner_pid == task->pid) {
		/* 全屏程序被信号终止时无法自行恢复屏幕。 */
		if (mode == MINUX_TTY_RAW)
			tty_echo("\033[0m\033[?25h\033[?1049l", 18);
		mode = MINUX_TTY_CANONICAL;
		raw_owner_pid = 0;
		head = committed = tail;
		wake_up_all(&readers);
	}
	arch_local_irq_restore(irq);
}

static bool line_ready(void *arg)
{
	(void)arg;
	return head != committed;
}

bool tty_readable(struct poll_table *table)
{
	poll_wait(table, &readers);
	return line_ready(NULL);
}

ssize_t tty_read(uintptr_t addr, size_t count, bool nonblock)
{
	u8 line[TTY_BUF_SIZE];
	size_t n = 0;
	bool eof = false;
	int err;

	if (!count)
		return 0;
	unsigned long irq = arch_local_irq_save();
	if (nonblock)
		err = line_ready(NULL) ? 0 : -EAGAIN;
	else
		err = wait_event_interruptible(&readers, line_ready, NULL);
	if (err) {
		arch_local_irq_restore(irq);
		return err;
	}
	while (head + n != committed) {
		u8 ch = input[(head + n) % TTY_BUF_SIZE];
		if (mode == MINUX_TTY_CANONICAL && ch == TTY_EOF) {
			eof = true;
			break;
		}
		if (n == count)
			break;
		line[n++] = ch;
		if (mode == MINUX_TTY_CANONICAL && ch == '\n')
			break;
	}
	size_t copied = n - copy_to_user(addr, line, n);
	head += copied;
	/* 恰好读完 Ctrl-D 前的数据时一并取走标记，空行首的 Ctrl-D 返回一次 0。 */
	if (eof && copied == n)
		head++;
	arch_local_irq_restore(irq);
	return n && !copied ? -EFAULT : (ssize_t)copied;
}
