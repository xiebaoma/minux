#include <minux/console.h>
#include <minux/errno.h>
#include <minux/fs.h>
#include <minux/irq.h>
#include <minux/uaccess.h>
#ifdef CONFIG_USER_TASKS
#include <minux/fcntl.h>
#include <minux/ioctl.h>
#include <minux/poll.h>
#include <minux/signal.h>
#include <minux/task.h>
#include <minux/wait.h>
#endif

static int tty_fg_pgrp;
static struct stream_operations console_ops;
static bool console_ready;

static void ensure_console_ready(void);

void tty_set_fg_pgrp(int pgid)
{
	unsigned long irq = arch_local_irq_save();

	tty_fg_pgrp = pgid;
	arch_local_irq_restore(irq);
}

int tty_get_fg_pgrp(void)
{
	unsigned long irq = arch_local_irq_save();
	int pgid = tty_fg_pgrp;

	arch_local_irq_restore(irq);
	return pgid;
}

static ssize_t console_write(struct file *file, uintptr_t addr, size_t count)
{
	char buf[256];
	size_t done = 0;

	(void)file;
	while (done < count) {
		size_t chunk = count - done;
		if (chunk > sizeof(buf))
			chunk = sizeof(buf);
		size_t copied = chunk - copy_from_user(buf, addr + done, chunk);

		early_console_write(buf, copied);
		done += copied;
		if (copied != chunk)
			break;
	}
	return done ? (ssize_t)done : -EFAULT;
}

#ifdef CONFIG_USER_TASKS
#define TTY_BUF_SIZE 512
#define TTY_HISTORY_SIZE 16
#define TTY_HISTORY_MAX (TTY_BUF_SIZE - 1)
#define TTY_INTR 3 /* Ctrl-C 清空输入环并向前台进程组发送 SIGINT。 */
#define TTY_EOF  4 /* Ctrl-D 在队列中标记行结束，读时不交给用户。 */

/* 单 hart：接收中断与 read 在关中断区间操作同一环。[head, committed) 已提交，
 * 光标在可编辑区间 [committed, tail] 内移动。 
 [ head .......... committed .......... cursor .......... tail ]
  └── 已提交、等 read() 取走 ──┘└─ 光标左边 ─┘└─ 光标右边 ─┘
                                ^ 当前编辑行，尚未提交
 */
static u8 input[TTY_BUF_SIZE];
static size_t head, committed, cursor, tail;
static enum { KEY_PLAIN, KEY_ESC, KEY_ARROW, KEY_SKIP_CSI } key_state;
static unsigned int tty_mode = MINUX_TTY_CANONICAL;
static int raw_owner_pid;
static struct {
	size_t len;
	u8 text[TTY_HISTORY_MAX];
} history[TTY_HISTORY_SIZE];
static size_t history_head, history_count, history_pos;
static u8 history_draft[TTY_HISTORY_MAX];
static size_t history_draft_len;
static int history_owner_pid, history_owner_pgrp;
static int comp_owner_pid, comp_owner_pgrp;
static bool comp_armed;
static bool comp_pending;
static bool comp_in_progress;
static u8 deferred[TTY_BUF_SIZE];
static size_t def_head, def_tail;
static struct wait_queue readers;

static void tty_receive_char_locked(u8 ch);

static void replay_deferred_locked(void)
{
	while (def_head != def_tail && !comp_pending && !comp_in_progress &&
	       tty_mode == MINUX_TTY_CANONICAL) {
		u8 next = deferred[def_head++ % TTY_BUF_SIZE];
		tty_receive_char_locked(next);
	}
}

static void echo_range(size_t start, size_t end)
{
	while (start != end) {
		size_t offset = start % TTY_BUF_SIZE;
		size_t len = TTY_BUF_SIZE - offset;
		if (len > end - start)
			len = end - start;
		early_console_write((const char *)&input[offset], len);
		start += len;
	}
}

/* 每行首次输入时用 DECSC 保存提示符后的起点。重放前缀也能跨过制表符。 */
static void echo_to_cursor(void)
{
	early_console_write("\0338", 2);
	echo_range(committed, cursor);
}

static void redraw_line(void)
{
	early_console_write("\0338", 2);
	echo_range(committed, tail);
	early_console_write("\033[K", 3);
	if (cursor != tail)
		echo_to_cursor();
}

static bool is_continuation(size_t pos)
{
	return (input[pos % TTY_BUF_SIZE] & 0xc0) == 0x80;
}

/* 有完整的 UTF-8 字节序列时整段移动，其他输入仍按单字节编辑。 */
static size_t next_char(size_t pos)
{
	u8 ch = input[pos % TTY_BUF_SIZE];
	size_t len = 1;
	if (ch >= 0xc2 && ch <= 0xdf)
		len = 2;
	else if (ch >= 0xe0 && ch <= 0xef)
		len = 3;
	else if (ch >= 0xf0 && ch <= 0xf4)
		len = 4;
	if (tail - pos < len)
		return pos + 1;
	for (size_t i = 1; i < len; i++)
		if (!is_continuation(pos + i))
			return pos + 1;
	return pos + len;
}

static size_t previous_char(void)
{
	size_t pos = cursor - 1;
	while (pos != committed && cursor - pos < 4 && is_continuation(pos))
		pos--;
	return next_char(pos) == cursor ? pos : cursor - 1;
}

static void reset_history_browse(void)
{
	history_pos = history_count;
	history_draft_len = 0;
}

static bool replace_history_line(const u8 *text, size_t len)
{
	if (len > TTY_HISTORY_MAX - (committed - head))
		return false;
	if (tail == committed)
		early_console_write("\0337", 2);
	for (size_t i = 0; i < len; i++)
		input[(committed + i) % TTY_BUF_SIZE] = text[i];
	tail = committed + len;
	cursor = tail;
	redraw_line();
	return true;
}

static void browse_history(bool older)
{
	size_t next_pos, len;
	const u8 *text;

	if (!history_owner_pid || tty_fg_pgrp != history_owner_pgrp)
		return;
	if (older) {
		if (!history_count || !history_pos)
			return;
		if (history_pos == history_count) {
			history_draft_len = tail - committed;
			for (size_t i = 0; i < history_draft_len; i++)
				history_draft[i] = input[(committed + i) % TTY_BUF_SIZE];
		}
		next_pos = history_pos - 1;
	} else {
		if (history_pos == history_count)
			return;
		next_pos = history_pos + 1;
	}
	if (next_pos == history_count) {
		text = history_draft;
		len = history_draft_len;
	} else {
		size_t slot = (history_head + next_pos) % TTY_HISTORY_SIZE;
		text = history[slot].text;
		len = history[slot].len;
	}
	if (replace_history_line(text, len))
		history_pos = next_pos;
}

/* CSI 和 SS3 方向键可能分多次中断到达。其他 CSI 键也不能混入命令。 */
static bool handle_cursor_key(u8 ch)
{
	if (ch == '\033') {
		key_state = KEY_ESC;
		return true;
	}
	if (key_state == KEY_ESC && (ch == '[' || ch == 'O')) {
		key_state = KEY_ARROW;
		return true;
	}
	if (key_state == KEY_ARROW || key_state == KEY_SKIP_CSI) {
		if (ch >= 0x20 && ch <= 0x3f) {
			key_state = KEY_SKIP_CSI;
			return true;
		}
		if (ch >= 0x40 && ch <= 0x7e) {
			if (key_state == KEY_ARROW && ch == 'D' && cursor != committed) {
				cursor = previous_char();
				echo_to_cursor();
			} else if (key_state == KEY_ARROW && ch == 'C' && cursor != tail) {
				size_t next = next_char(cursor);
				echo_range(cursor, next);
				cursor = next;
			} else if (key_state == KEY_ARROW && ch == 'A') {
				browse_history(true);
			} else if (key_state == KEY_ARROW && ch == 'B') {
				browse_history(false);
			}
			key_state = KEY_PLAIN;
			return true;
		}
	}
	key_state = KEY_PLAIN;
	return false;
}

/* 调用者已经关闭本地中断，模式切换和任务退出都丢弃未消费的输入。 */
static void reset_input_locked(void)
{
	head = committed = cursor = tail = 0;
	key_state = KEY_PLAIN;
	comp_pending = false;
	comp_in_progress = false;
	def_head = def_tail = 0;
	reset_history_browse();
}

void tty_task_exit(struct task_struct *task)
{
	unsigned long irq = arch_local_irq_save();

	ensure_console_ready();
	if (task->pid > 0 && raw_owner_pid == task->pid) {
		tty_mode = MINUX_TTY_CANONICAL;
		raw_owner_pid = 0;
		reset_input_locked();
		early_console_write("\033[0m\033[?25h\033[?1049l", 18);
		wake_up_all(&readers);
	}
	if (task->pid > 0 && history_owner_pid == task->pid) {
		history_owner_pid = history_owner_pgrp = 0;
		history_head = history_count = history_pos = 0;
		history_draft_len = 0;
	}
	if (task->pid > 0 && comp_owner_pid == task->pid) {
		comp_owner_pid = comp_owner_pgrp = 0;
		comp_armed = false;
		comp_pending = false;
		comp_in_progress = false;
		def_head = def_tail = 0;
	}
	arch_local_irq_restore(irq);
}

static void tty_receive_char_locked(u8 ch)
{
	if (tty_mode == MINUX_TTY_RAW) {
		if (ch == TTY_INTR) {
			reset_input_locked();
			if (tty_fg_pgrp > 0)
				signal_send_pgid(tty_fg_pgrp, SIGINT);
			return;
		}
		if (tail - head >= TTY_BUF_SIZE)
			return;
		input[tail++ % TTY_BUF_SIZE] = ch;
		committed = cursor = tail;
		wake_up_all(&readers);
		return;
	}
	if (comp_pending || comp_in_progress) {
		if (ch == TTY_INTR) {
			if (!comp_in_progress)
				echo_range(cursor, tail);
			reset_input_locked();
			early_console_write("^C\n", 3);
			if (tty_fg_pgrp > 0)
				signal_send_pgid(tty_fg_pgrp, SIGINT);
			wake_up_all(&readers);
			return;
		}
		if (def_tail - def_head < TTY_BUF_SIZE)
			deferred[def_tail++ % TTY_BUF_SIZE] = ch;
		return;
	}
	if (handle_cursor_key(ch))
		return;
	if (ch == '\t' && comp_armed && head == committed &&
	    comp_owner_pid && tty_fg_pgrp == comp_owner_pgrp) {
		comp_pending = true;
		wake_up_all(&readers);
		return;
	}
	if (ch == TTY_INTR) {
		echo_range(cursor, tail);
		reset_input_locked();
		early_console_write("^C\n", 3);
		if (tty_fg_pgrp > 0)
			signal_send_pgid(tty_fg_pgrp, SIGINT);
		return;
	}
	if (ch == '\b' || ch == 0x7f) {
		if (cursor == committed)
			return;
		size_t old_cursor = cursor;
		cursor = previous_char();
		size_t removed = old_cursor - cursor;
		tail -= removed;
		if (cursor == tail && input[cursor % TTY_BUF_SIZE] >= ' ' &&
		    input[cursor % TTY_BUF_SIZE] <= '~') {
			early_console_write("\b \b", 3);
			return;
		}
		for (size_t i = cursor; i != tail; i++)
			input[i % TTY_BUF_SIZE] = input[(i + removed) % TTY_BUF_SIZE];
		redraw_line();
		return;
	}
	if (ch == '\r')
		ch = '\n';
	bool end = ch == '\n' || ch == TTY_EOF;
	/* 留一个位置给换行或 EOF，使长行始终能提交。 */
	if (tail - head >= (end ? TTY_BUF_SIZE : TTY_BUF_SIZE - 1))
		return;
	if (end) {
		echo_range(cursor, tail);
		input[tail++ % TTY_BUF_SIZE] = ch;
		if (ch == '\n')
			early_console_write("\n", 1);
		committed = cursor = tail;
		reset_history_browse();
		wake_up_all(&readers);
		return;
	}
	if (tail == committed)
		early_console_write("\0337", 2);
	for (size_t i = tail; i != cursor; i--)
		input[i % TTY_BUF_SIZE] = input[(i - 1) % TTY_BUF_SIZE];
	input[cursor++ % TTY_BUF_SIZE] = ch;
	tail++;
	if (cursor == tail)
		early_console_write((const char *)&ch, 1);
	else
		redraw_line();
}

void tty_receive_char(u8 ch)
{
	ensure_console_ready();
	tty_receive_char_locked(ch);
}

static bool line_ready(void *arg)
{
	(void)arg;
	return head != committed;
}

static bool completion_ready(void *arg)
{
	(void)arg;
	return head != committed || comp_pending || tty_mode != MINUX_TTY_CANONICAL;
}

static unsigned int console_poll(struct file *file, struct poll_table *table)
{
	unsigned int events = 0;

	if (file->access != O_WRONLY) {
		poll_wait(table, &readers);
		if (line_ready(NULL))
			events |= POLLIN | POLLRDNORM;
	}
	if (file->access != O_RDONLY)
		events |= POLLOUT | POLLWRNORM;
	return events;
}

static ssize_t console_read(struct file *file, uintptr_t addr, size_t count)
{
	u8 line[TTY_BUF_SIZE];
	size_t n = 0;
	bool eof = false;
	int err;

	if (!count)
		return 0;
	unsigned long irq = arch_local_irq_save();
	if (file->flags & O_NONBLOCK)
		err = line_ready(NULL) ? 0 : -EAGAIN;
	else
		err = wait_event_interruptible(&readers, line_ready, NULL);
	if (err) {
		arch_local_irq_restore(irq);
		return err;
	}
	while (head + n != committed) {
		u8 ch = input[(head + n) % TTY_BUF_SIZE];
		if (tty_mode != MINUX_TTY_RAW && ch == TTY_EOF) {
			eof = true;
			break;
		}
		if (n == count)
			break;
		line[n++] = ch;
		if (tty_mode != MINUX_TTY_RAW && ch == '\n')
			break;
	}
	size_t copied = n - copy_to_user(addr, line, n);
	head += copied;
	/* 恰好读完 Ctrl-D 前的数据时一并取走标记；空行首的 Ctrl-D 返回一次 0。 */
	if (eof && copied == n)
		head++;
	arch_local_irq_restore(irq);
	return n && !copied ? -EFAULT : (ssize_t)copied;
}

static long history_submit(uintptr_t arg)
{
	struct minux_history_entry entry;
	u8 text[TTY_HISTORY_MAX];
	struct task_struct *task = task_current();
	int err = 0;

	if (copy_from_user(&entry, arg, sizeof(entry)))
		return -EFAULT;
	if (entry.len > sizeof(text))
		return -E2BIG;
	if (!entry.len)
		return 0;
	if (copy_from_user(text, (uintptr_t)entry.data, entry.len))
		return -EFAULT;
	if (task->pid <= 0)
		return -EPERM;

	unsigned long irq = arch_local_irq_save();
	if (tty_mode != MINUX_TTY_CANONICAL) {
		err = -EBUSY;
	} else if (history_owner_pid && history_owner_pid != task->pid) {
		err = -EBUSY;
	} else if (tty_fg_pgrp != task->pgid ||
		   (history_owner_pid && history_owner_pgrp != task->pgid)) {
		err = -EPERM;
	} else {
		size_t slot;
		if (!history_owner_pid) {
			history_owner_pid = task->pid;
			history_owner_pgrp = task->pgid;
		}
		if (history_count == TTY_HISTORY_SIZE) {
			slot = history_head;
			history_head = (history_head + 1) % TTY_HISTORY_SIZE;
		} else {
			slot = (history_head + history_count) % TTY_HISTORY_SIZE;
			history_count++;
		}
		history[slot].len = entry.len;
		for (size_t i = 0; i < entry.len; i++)
			history[slot].text[i] = text[i];
		reset_history_browse();
	}
	arch_local_irq_restore(irq);
	return err;
}

static long completion_wait(uintptr_t arg)
{
	struct minux_tty_completion req;
	u8 text[TTY_BUF_SIZE];
	struct task_struct *task = task_current();
	int err;

	if (copy_from_user(&req, arg, sizeof(req)))
		return -EFAULT;
	if (req.flags & ~MINUX_TTY_WAIT_REGISTER)
		return -EINVAL;
	if (task->pid <= 0)
		return -EPERM;

	unsigned long irq = arch_local_irq_save();
	if (tty_mode != MINUX_TTY_CANONICAL) {
		arch_local_irq_restore(irq);
		return -EBUSY;
	}
	if (tty_fg_pgrp != task->pgid) {
		arch_local_irq_restore(irq);
		return -EPERM;
	}
	comp_owner_pid = task->pid;
	comp_owner_pgrp = task->pgid;
	comp_armed = true;
	if (req.flags & MINUX_TTY_WAIT_REGISTER) {
		arch_local_irq_restore(irq);
		return 0;
	}
	err = wait_event_interruptible(&readers, completion_ready, NULL);
	if (err) {
		arch_local_irq_restore(irq);
		return err;
	}
	if (tty_mode != MINUX_TTY_CANONICAL) {
		arch_local_irq_restore(irq);
		return -EBUSY;
	}
	if (head != committed) {
		comp_armed = false;
		req.event = MINUX_TTY_EVENT_LINE;
		req.len = 0;
		req.cursor = 0;
		arch_local_irq_restore(irq);
		return copy_to_user_exact(arg, &req, sizeof(req));
	}
	size_t len = tail - committed;
	size_t cur = cursor - committed;
	if (len > req.cap) {
		comp_pending = false;
		replay_deferred_locked();
		arch_local_irq_restore(irq);
		return -ERANGE;
	}
	for (size_t i = 0; i < len; i++)
		text[i] = input[(committed + i) % TTY_BUF_SIZE];
	comp_pending = false;
	comp_in_progress = true;
	arch_local_irq_restore(irq);

	req.event = MINUX_TTY_EVENT_TAB;
	req.len = (unsigned int)len;
	req.cursor = (unsigned int)cur;
	if ((len && copy_to_user((uintptr_t)req.data, text, len)) ||
	    copy_to_user_exact(arg, &req, sizeof(req))) {
		irq = arch_local_irq_save();
		if (comp_owner_pid == task->pid && comp_in_progress) {
			comp_in_progress = false;
			replay_deferred_locked();
		}
		arch_local_irq_restore(irq);
		return -EFAULT;
	}
	return 0;
}

static long completion_apply(uintptr_t arg)
{
	struct minux_tty_edit edit;
	u8 text[TTY_BUF_SIZE];
	struct task_struct *task = task_current();
	int err = 0;

	if (copy_from_user(&edit, arg, sizeof(edit)))
		return -EFAULT;
	if (edit.flags != MINUX_TTY_REDRAW_INPLACE &&
	    edit.flags != MINUX_TTY_REDRAW_REANCHOR)
		return -EINVAL;
	if (edit.len >= TTY_BUF_SIZE || edit.cursor > edit.len)
		return -EINVAL;
	if (edit.len && copy_from_user(text, (uintptr_t)edit.data, edit.len))
		return -EFAULT;

	unsigned long irq = arch_local_irq_save();
	if (tty_mode != MINUX_TTY_CANONICAL || !comp_in_progress ||
	    comp_owner_pid != task->pid) {
		arch_local_irq_restore(irq);
		return -EAGAIN;
	}
	if (edit.len > (TTY_BUF_SIZE - 1) - (committed - head)) {
		err = -E2BIG;
	} else if (edit.flags == MINUX_TTY_REDRAW_REANCHOR) {
		early_console_write("\0337", 2);
		for (size_t i = 0; i < edit.len; i++)
			input[(committed + i) % TTY_BUF_SIZE] = text[i];
		tail = committed + edit.len;
		cursor = committed + edit.cursor;
		echo_range(committed, tail);
		if (cursor != tail)
			echo_to_cursor();
	} else {
		size_t old_len = tail - committed;
		size_t old_cur = cursor - committed;
		bool same_prefix = edit.len >= old_len;
		for (size_t i = 0; same_prefix && i < old_len; i++) {
			if (input[(committed + i) % TTY_BUF_SIZE] != text[i])
				same_prefix = false;
		}
		if (same_prefix && edit.len == old_len && edit.cursor == old_cur) {
			/* 未发生修改，不重绘终端。 */
		} else if (same_prefix && old_len > 0 && old_cur == old_len &&
			   edit.len > old_len && edit.cursor == edit.len) {
			for (size_t i = old_len; i < edit.len; i++)
				input[(committed + i) % TTY_BUF_SIZE] = text[i];
			tail = committed + edit.len;
			cursor = tail;
			early_console_write((const char *)&text[old_len], edit.len - old_len);
		} else {
			if (old_len == 0 && edit.len > 0)
				early_console_write("\0337", 2);
			for (size_t i = 0; i < edit.len; i++)
				input[(committed + i) % TTY_BUF_SIZE] = text[i];
			tail = committed + edit.len;
			cursor = committed + edit.cursor;
			redraw_line();
		}
	}
	comp_in_progress = false;
	replay_deferred_locked();
	arch_local_irq_restore(irq);
	return err;
}

static long console_ioctl(struct file *file, unsigned int cmd, uintptr_t arg)
{
	int pgrp;

	(void)file;
	switch (cmd) {
	case TIOCGPGRP:
		pgrp = tty_get_fg_pgrp();
		return copy_to_user_exact(arg, &pgrp, sizeof(pgrp));
	case TIOCSPGRP:
		if (copy_from_user(&pgrp, arg, sizeof(pgrp)))
			return -EFAULT;
		if (pgrp <= 0)
			return -EINVAL;
		unsigned long irq = arch_local_irq_save();
		if (!task_pgid_exists(pgrp)) {
			arch_local_irq_restore(irq);
			return -ESRCH;
		}
		tty_fg_pgrp = pgrp;
		reset_history_browse();
		if (pgrp != comp_owner_pgrp &&
		    (comp_pending || comp_in_progress || def_head != def_tail)) {
			bool had_tab = comp_pending;
			comp_armed = false;
			comp_pending = false;
			comp_in_progress = false;
			if (had_tab)
				tty_receive_char_locked('\t');
			replay_deferred_locked();
		}
		arch_local_irq_restore(irq);
		return 0;
	case TIOCPHIST:
		return history_submit(arg);
	case TIOCCWAIT:
		return completion_wait(arg);
	case TIOCCAPPLY:
		return completion_apply(arg);
	case TIOCGMODE: {
		unsigned long irq = arch_local_irq_save();
		unsigned int mode = tty_mode;

		arch_local_irq_restore(irq);
		return copy_to_user_exact(arg, &mode, sizeof(mode));
	}
	case TIOCSMODE: {
		unsigned int mode;
		int pid = task_current()->pid;
		int err = 0;

		if (copy_from_user(&mode, arg, sizeof(mode)))
			return -EFAULT;
		if (mode != MINUX_TTY_CANONICAL && mode != MINUX_TTY_RAW)
			return -EINVAL;
		unsigned long irq = arch_local_irq_save();
		if (mode == MINUX_TTY_RAW && pid <= 0) {
			err = -EPERM;
		} else if (raw_owner_pid && raw_owner_pid != pid) {
			err = -EBUSY;
		} else {
			tty_mode = mode;
			raw_owner_pid = mode == MINUX_TTY_RAW ? pid : 0;
			reset_input_locked();
			wake_up_all(&readers);
		}
		arch_local_irq_restore(irq);
		return err;
	}
	case TIOCGWINSZ: {
		/* 串口没有真实的窗口尺寸，报告传统的 80×24 供工具排版。 */
		struct winsize size = {
			.ws_row = 24,
			.ws_col = 80,
		};

		return copy_to_user_exact(arg, &size, sizeof(size));
	}
	default:
		return -ENOTTY;
	}
}
#else
static ssize_t console_read(struct file *file, uintptr_t addr, size_t count)
{
	(void)file;
	(void)addr;
	(void)count;
	return 0;
}
#endif

/* 启动期填充函数表和等待队列，避免在无重定位 PIE 内核中产生动态重定位。 */
static void ensure_console_ready(void)
{
	if (console_ready)
		return;
#ifdef CONFIG_USER_TASKS
	init_wait_queue(&readers);
	console_ops.poll = console_poll;
	console_ops.ioctl = console_ioctl;
#endif
	console_ops.read = console_read;
	console_ops.write = console_write;
	console_ready = true;
}

const struct stream_operations *console_get_operations(void)
{
	unsigned long irq = arch_local_irq_save();

	ensure_console_ready();
	arch_local_irq_restore(irq);
	return &console_ops;
}
