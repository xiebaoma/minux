/* 独立的 RV64 用户态 ELF。失败行号作为退出码显示在串口上。 */
#include "syscall.h"
#include "../user_wait_probe.h"
#include <minux/errno.h>
#include <minux/fcntl.h>
#include <minux/fdtable.h>
#include <minux/ioctl.h>
#include <minux/limits.h>
#include <minux/signal.h>

static void __attribute__((noreturn)) finish(int status)
{
	call(__NR_exit, status, 0, 0, 0);
	__builtin_unreachable();
}

#define REQUIRE(expr) do { if (!(expr)) finish(__LINE__); } while (0)

static long pipe2(int fds[2], int flags)
{
	return call(__NR_pipe2, (long)fds, flags, 0, 0);
}

static long rd(int fd, void *dst, unsigned long n)
{
	return call(__NR_read, fd, (long)dst, n, 0);
}

static long wr(int fd, const void *src, unsigned long n)
{
	return call(__NR_write, fd, (long)src, n, 0);
}

static void close_fd(int fd)
{
	REQUIRE(call(__NR_close, fd, 0, 0, 0) == 0);
}

static long fork_child(void)
{
	long pid = call(__NR_clone, SIGCHLD, 0, 0, 0);
	REQUIRE(pid >= 0);
	return pid;
}

static void reap(long pid)
{
	int status = -1;
	REQUIRE(call(__NR_wait4, pid, (long)&status, 0, 0) == pid && status == 0);
}

static void test_errors(void)
{
	int fds[2] = { -1, -2 };
	char c;

	REQUIRE(pipe2(fds, 1) == -EINVAL && fds[0] == -1 && fds[1] == -2);
	REQUIRE(pipe2((void *)0, 0) == -EFAULT);
	REQUIRE(pipe2(fds, 0) == 0 && fds[0] == 0 && fds[1] == 1);
	REQUIRE(rd(fds[1], &c, 1) == -EBADF && wr(fds[0], "x", 1) == -EBADF);
	REQUIRE(rd(fds[0], 0, 0) == 0 && wr(fds[1], 0, 0) == 0);
	REQUIRE(wr(fds[1], 0, 1) == -EFAULT && wr(fds[1], "x", 1) == 1);
	REQUIRE(rd(fds[0], 0, 1) == -EFAULT);
	REQUIRE(rd(fds[0], &c, 1) == 1 && c == 'x');
	close_fd(fds[0]);
	REQUIRE(wr(fds[1], "x", 1) == -EPIPE);
	close_fd(fds[1]);

	for (int i = 0; i < FD_MAX - 1; i++)
		REQUIRE(call(__NR_openat, AT_FDCWD, (long)"/init", O_RDONLY, 0) == i);
	fds[0] = fds[1] = -1;
	REQUIRE(pipe2(fds, 0) == -EMFILE && fds[0] == -1 && fds[1] == -1);
	close_fd(0);
	REQUIRE(pipe2(fds, 0) == 0 && fds[0] == 0 && fds[1] == FD_MAX - 1);
	for (int i = 0; i < FD_MAX; i++)
		close_fd(i);
}

static unsigned char payload[2 * PIPE_BUF + 173];

static void test_nonblocking(void)
{
	int fds[2];
	char c;

	REQUIRE(pipe2(fds, O_NONBLOCK) == 0);
	REQUIRE(rd(fds[0], &c, 1) == -EAGAIN);
	payload[0] = 'Q';
	REQUIRE(wr(fds[1], payload, PIPE_BUF) == PIPE_BUF);
	REQUIRE(wr(fds[1], "X", 1) == -EAGAIN);
	REQUIRE(rd(fds[0], &c, 1) == 1 && c == 'Q');
	/* 只有一字节空闲，小写入必须整体失败，大写入可以写入这一字节。 */
	REQUIRE(wr(fds[1], "XY", 2) == -EAGAIN);
	REQUIRE(wr(fds[1], payload, PIPE_BUF + 1) == 1);
	close_fd(fds[1]);
	REQUIRE(rd(fds[0], payload, PIPE_BUF - 1) == PIPE_BUF - 1);
	REQUIRE(rd(fds[0], &c, 1) == 1 && c == 'Q');
	REQUIRE(rd(fds[0], &c, 1) == 0);
	close_fd(fds[0]);

	REQUIRE(pipe2(fds, O_NONBLOCK) == 0);
	REQUIRE(wr(fds[1], payload, PIPE_BUF + 1) == PIPE_BUF);
	close_fd(fds[0]);
	REQUIRE(wr(fds[1], "X", 1) == -EPIPE);
	close_fd(fds[1]);
}

static void test_dup3(void)
{
	int ends[2];
	char c;
	long file = call(__NR_openat, AT_FDCWD, (long)"/init", O_RDONLY, 0);
	REQUIRE(file == 0 && pipe2(ends, 0) == 0);
	int alias = ends[1];
	REQUIRE(call(__NR_dup3, file, file, 0, 0) == -EINVAL);
	REQUIRE(call(__NR_dup3, file, alias, 1, 0) == -EINVAL);
	REQUIRE(call(__NR_dup3, FD_MAX, alias, 0, 0) == -EBADF);
	REQUIRE(call(__NR_dup3, file, -1, 0, 0) == -EBADF);
	REQUIRE(call(__NR_dup3, file, FD_MAX, 0, 0) == -EBADF);
	REQUIRE(wr(alias, "x", 1) == 1 && rd(ends[0], &c, 1) == 1 && c == 'x');
	/* 替换最后一个写端使管道到达 EOF，复制后的文件共享读位置。 */
	REQUIRE(call(__NR_dup3, file, alias, 0, 0) == alias);
	REQUIRE(rd(ends[0], &c, 1) == 0);
	REQUIRE(rd(file, &c, 1) == 1 && c == 0x7f);
	REQUIRE(rd(alias, &c, 1) == 1 && c == 'E');
	REQUIRE(call(__NR_dup3, file, alias, 0, 0) == alias);
	close_fd(file);
	REQUIRE(rd(alias, &c, 1) == 1 && c == 'L');
	close_fd(ends[0]);
	close_fd(alias);
}

static void test_stream(void)
{
	unsigned char buf[317];
	int fds[2];

	for (unsigned int i = 0; i < sizeof(payload); i++)
		payload[i] = (unsigned char)(i * 31 + i / 256);
	REQUIRE(pipe2(fds, 0) == 0);
	long pid = fork_child();
	if (!pid) {
		close_fd(fds[0]);
		REQUIRE(wr(fds[1], payload, sizeof(payload)) == sizeof(payload));
		finish(0); /* 最后的写端由退出路径自动关闭。 */
	}
	close_fd(fds[1]);
	unsigned long offset = 0;
	for (;;) {
		long n = rd(fds[0], buf, sizeof(buf));
		REQUIRE(n >= 0 && (unsigned long)n <= sizeof(payload) - offset);
		if (!n)
			break;
		for (long i = 0; i < n; i++)
			REQUIRE(buf[i] == payload[offset + i]);
		offset += n;
	}
	REQUIRE(offset == sizeof(payload));
	close_fd(fds[0]);
	reap(pid);
}

/* 剩余空间只有一字节，两个字节的小写入需整体等待。随后跨环末读回。 */
static void test_small_write(void)
{
	int fds[2];
	REQUIRE(pipe2(fds, 0) == 0);
	REQUIRE(wr(fds[1], payload, PIPE_BUF - 1) == PIPE_BUF - 1);
	long pid = fork_child();
	if (!pid) {
		close_fd(fds[1]);
		REQUIRE(rd(fds[0], payload, PIPE_BUF) == PIPE_BUF - 1);
		REQUIRE(rd(fds[0], payload, 2) == 2 && payload[0] == 'x' && payload[1] == 'y');
		REQUIRE(rd(fds[0], payload, 1) == 0);
		finish(0);
	}
	close_fd(fds[0]);
	REQUIRE(wr(fds[1], "xy", 2) == 2);
	close_fd(fds[1]);
	reap(pid);
}

static void test_peer_close(void)
{
	int fds[2];
	char c;

	REQUIRE(pipe2(fds, 0) == 0);
	long pid = fork_child();
	if (!pid)
		finish(0);
	close_fd(fds[1]);
	REQUIRE(rd(fds[0], &c, 1) == 0);
	close_fd(fds[0]);
	reap(pid);

	REQUIRE(pipe2(fds, 0) == 0);
	REQUIRE(wr(fds[1], payload, PIPE_BUF) == PIPE_BUF);
	pid = fork_child();
	if (!pid)
		finish(0);
	close_fd(fds[0]);
	REQUIRE(wr(fds[1], "x", 1) == -EPIPE);
	close_fd(fds[1]);
	reap(pid);
}

static void reap_status(long pid, int expected)
{
	int status = -1;
	REQUIRE(call(__NR_wait4, pid, (long)&status, 0, 0) == pid && status == expected);
}

static void set_sigint_handler(minux_sighandler_t handler)
{
	struct minux_sigaction act = { .sa_handler = handler };
	REQUIRE(call(__NR_rt_sigaction, SIGINT, (long)&act, 0, sizeof(minux_sigset_t)) == 0);
}

static void yield_to_children(void)
{
	long y = fork_child();
	if (!y)
		finish(0);
	reap(y);
}

static void test_pipe_signal_interrupt(void)
{
	unsigned char buf[256];
	int rd_fds[2], full_fds[2], part_fds[2];

	for (unsigned int i = 0; i < PIPE_BUF + 100; i++)
		payload[i] = (unsigned char)(i * 19 + 3);

	REQUIRE(pipe2(rd_fds, 0) == 0);
	REQUIRE(pipe2(full_fds, 0) == 0);
	REQUIRE(pipe2(part_fds, 0) == 0);
	REQUIRE(wr(full_fds[1], payload, PIPE_BUF) == PIPE_BUF);

	long c_read = fork_child();
	if (!c_read) {
		close_fd(rd_fds[1]);
		rd(rd_fds[0], buf, 1);
		finish(91);
	}
	close_fd(rd_fds[0]);

	long c_full = fork_child();
	if (!c_full) {
		close_fd(full_fds[0]);
		wr(full_fds[1], "z", 1);
		finish(92);
	}
	close_fd(full_fds[1]);

	long c_part = fork_child();
	if (!c_part) {
		close_fd(part_fds[0]);
		wr(part_fds[1], payload, PIPE_BUF + 100);
		finish(93);
	}
	close_fd(part_fds[1]);

	/* 确保三个子进程分别阻塞于 pipe_read、零进度 pipe_write 与部分写入后的 pipe_write。 */
	yield_to_children();

	REQUIRE(call(__NR_kill, c_read, SIGINT, 0, 0) == 0);
	REQUIRE(call(__NR_kill, c_full, SIGINT, 0, 0) == 0);
	REQUIRE(call(__NR_kill, c_part, SIGINT, 0, 0) == 0);
	reap_status(c_read, SIGINT);
	reap_status(c_full, SIGINT);
	reap_status(c_part, SIGINT);

	/* c_part 在阻塞前写入的前 PIPE_BUF 字节应完整保留，写端随退出关闭后返回 EOF。 */
	unsigned long offset = 0;
	for (;;) {
		long n = rd(part_fds[0], buf, sizeof(buf));
		REQUIRE(n >= 0 && (unsigned long)n <= PIPE_BUF - offset);
		if (!n)
			break;
		for (long i = 0; i < n; i++)
			REQUIRE(buf[i] == payload[offset + i]);
		offset += n;
	}
	REQUIRE(offset == PIPE_BUF);

	close_fd(rd_fds[1]);
	close_fd(full_fds[0]);
	close_fd(part_fds[0]);
}

static void test_tty_ioctl_and_ctrl_c(void)
{
	int fds[2];
	int pgrp = -1, arg = 0;
	char buf[8];

	REQUIRE(call(__NR_ioctl, -1, TIOCGPGRP, (long)&pgrp, 0) == -EBADF);

	long reg = call(__NR_openat, AT_FDCWD, (long)"/init", O_RDONLY, 0);
	long dir = call(__NR_openat, AT_FDCWD, (long)"/tmp", O_RDONLY | O_DIRECTORY, 0);
	REQUIRE(reg >= 0 && dir >= 0 && pipe2(fds, 0) == 0);
	REQUIRE(call(__NR_ioctl, reg, TIOCGPGRP, (long)&pgrp, 0) == -ENOTTY);
	REQUIRE(call(__NR_ioctl, dir, TIOCGPGRP, (long)&pgrp, 0) == -ENOTTY);
	REQUIRE(call(__NR_ioctl, fds[0], TIOCGPGRP, (long)&pgrp, 0) == -ENOTTY);
	REQUIRE(call(__NR_ioctl, fds[1], TIOCGPGRP, (long)&pgrp, 0) == -ENOTTY);
	close_fd(reg);
	close_fd(dir);
	close_fd(fds[0]);
	close_fd(fds[1]);

	long tty = call(__NR_openat, AT_FDCWD, (long)"/dev/console", O_RDONLY, 0);
	REQUIRE(tty >= 0);
	REQUIRE(call(__NR_ioctl, tty, 0x5499, (long)&pgrp, 0) == -ENOTTY);
	REQUIRE(call(__NR_ioctl, tty, TIOCGPGRP, 1, 0) == -EFAULT);
	REQUIRE(call(__NR_ioctl, tty, TIOCSPGRP, 1, 0) == -EFAULT);
	arg = 0;
	REQUIRE(call(__NR_ioctl, tty, TIOCSPGRP, (long)&arg, 0) == -EINVAL);
	arg = -1;
	REQUIRE(call(__NR_ioctl, tty, TIOCSPGRP, (long)&arg, 0) == -EINVAL);
	arg = 0x7ffff;
	REQUIRE(call(__NR_ioctl, tty, TIOCSPGRP, (long)&arg, 0) == -ESRCH);

	int self_pgid = (int)call(__NR_getpgid, 0, 0, 0, 0);
	REQUIRE(self_pgid > 0);
	REQUIRE(call(__NR_ioctl, tty, TIOCSPGRP, (long)&self_pgid, 0) == 0);
	REQUIRE(call(__NR_ioctl, tty, TIOCGPGRP, (long)&pgrp, 0) == 0 && pgrp == self_pgid);

	/* 模拟前台 cat | cat：p1 睡在 TTY，p2 睡在管道，收到 Ctrl-C 后双双按 SIGINT 退出。 */
	set_sigint_handler(SIG_IGN);
	REQUIRE(pipe2(fds, 0) == 0);

	long p1 = fork_child();
	if (!p1) {
		REQUIRE(call(__NR_setpgid, 0, 0, 0, 0) == 0);
		set_sigint_handler(SIG_DFL);
		close_fd(fds[0]);
		rd(tty, buf, sizeof(buf));
		finish(94);
	}
	REQUIRE(call(__NR_setpgid, p1, p1, 0, 0) == 0);

	long p2 = fork_child();
	if (!p2) {
		REQUIRE(call(__NR_setpgid, 0, p1, 0, 0) == 0);
		set_sigint_handler(SIG_DFL);
		close_fd(tty);
		close_fd(fds[1]);
		rd(fds[0], buf, sizeof(buf));
		finish(95);
	}
	REQUIRE(call(__NR_setpgid, p2, p1, 0, 0) == 0);
	close_fd(fds[0]);
	close_fd(fds[1]);

	int fg = (int)p1;
	REQUIRE(call(__NR_ioctl, tty, TIOCSPGRP, (long)&fg, 0) == 0);
	yield_to_children();

	/* 注入 "ab\x03OK\n"：丢弃未提交的 "ab"，终止前台组 p1/p2，保留后续 "OK\n"。 */
	REQUIRE(call(__NR_test_wait, WAIT_PROBE_TTY_INTR, 0, 0, 0) == 0);

	int st1 = -1, st2 = -1;
	long r1 = call(__NR_wait4, -fg, (long)&st1, 0, 0);
	long r2 = call(__NR_wait4, -fg, (long)&st2, 0, 0);
	REQUIRE((r1 == p1 && r2 == p2) || (r1 == p2 && r2 == p1));
	REQUIRE(st1 == SIGINT && st2 == SIGINT);
	REQUIRE(call(__NR_wait4, -fg, 0, 0, 0) == -ECHILD);

	REQUIRE(call(__NR_ioctl, tty, TIOCSPGRP, (long)&self_pgid, 0) == 0);
	set_sigint_handler(SIG_DFL);
	REQUIRE(rd(tty, buf, sizeof(buf)) == 3 &&
		buf[0] == 'O' && buf[1] == 'K' && buf[2] == '\n');
	close_fd(tty);
}

void _start(void)
{
	test_errors();
	test_nonblocking();
	test_dup3();
	test_stream();
	test_small_write();
	test_peer_close();
	test_pipe_signal_interrupt();
	test_tty_ioctl_and_ctrl_c();
	finish(0);
}
