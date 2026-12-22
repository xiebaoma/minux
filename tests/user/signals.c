#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#define PIPE_CAPACITY 4096
#define REQUIRE(expr) do { if (!(expr)) _exit(__LINE__); } while (0)

static int parse_int(const char *s)
{
	int v = 0;

	REQUIRE(s && *s);
	for (; *s; s++) {
		REQUIRE(*s >= '0' && *s <= '9');
		v = v * 10 + (*s - '0');
	}
	return v;
}

static void format_int(int v, char *buf)
{
	char tmp[16];
	int n = 0;

	if (v == 0) {
		buf[0] = '0';
		buf[1] = '\0';
		return;
	}
	while (v > 0) {
		tmp[n++] = (char)('0' + (v % 10));
		v /= 10;
	}
	for (int i = 0; i < n; i++)
		buf[i] = tmp[n - 1 - i];
	buf[n] = '\0';
}

static void yield_once(void)
{
	int status = -1;
	pid_t pid = fork();

	REQUIRE(pid >= 0);
	if (!pid)
		_exit(0);
	REQUIRE(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/*
 * 验证进程组继承、僵尸组长存续期并入、execve 后 PGID/SIG_IGN/信号掩码保持及 EACCES。
 */
static void test_pgrp_and_exec_inheritance(void)
{
	int status = -1;
	pid_t leader = fork();

	REQUIRE(leader >= 0);
	if (!leader) {
		REQUIRE(setpgid(0, 0) == 0);
		_exit(7);
	}
	REQUIRE(setpgid(leader, leader) == 0);
	yield_once();

	/* leader 已退出为僵尸但尚未 waitpid 回收，同会话新子进程仍可并入该进程组。 */
	pid_t member = fork();
	REQUIRE(member >= 0);
	if (!member) {
		REQUIRE(setpgid(0, leader) == 0 && getpgrp() == leader);
		_exit(9);
	}
	REQUIRE(setpgid(member, leader) == 0 && getpgid(member) == leader);
	REQUIRE(waitpid(-leader, &status, 0) == leader &&
		WIFEXITED(status) && WEXITSTATUS(status) == 7);
	REQUIRE(waitpid(-leader, &status, 0) == member &&
		WIFEXITED(status) && WEXITSTATUS(status) == 9);
	REQUIRE(waitpid(-leader, &status, 0) == -1 && errno == ECHILD);

	/* 验证 SIG_IGN、信号屏蔽位与 PGID 均跨 execve 保留，且父进程对已 exec 子进程 setpgid 报 EACCES。 */
	int c2p[2], p2c[2];
	REQUIRE(pipe(c2p) == 0 && pipe(p2c) == 0);

	pid_t exec_child = fork();
	REQUIRE(exec_child >= 0);
	if (!exec_child) {
		char pgid_str[16], rfd_str[16], wfd_str[16];
		sigset_t block_term;

		REQUIRE(setpgid(0, 0) == 0);
		REQUIRE(signal(SIGINT, SIG_IGN) == SIG_DFL);
		REQUIRE(sigemptyset(&block_term) == 0 && sigaddset(&block_term, SIGTERM) == 0);
		REQUIRE(sigprocmask(SIG_BLOCK, &block_term, NULL) == 0);
		close(c2p[0]);
		close(p2c[1]);

		format_int(getpgrp(), pgid_str);
		format_int(p2c[0], rfd_str);
		format_int(c2p[1], wfd_str);
		char *argv[] = { "/test/signals", "exec-probe", pgid_str, rfd_str, wfd_str, NULL };
		execve(argv[0], argv, NULL);
		_exit(127);
	}
	REQUIRE(setpgid(exec_child, exec_child) == 0 || errno == EACCES);
	close(c2p[1]);
	close(p2c[0]);

	char ready = 0;
	REQUIRE(read(c2p[0], &ready, 1) == 1 && ready == 'R');
	REQUIRE(setpgid(exec_child, exec_child) == -1 && errno == EACCES);
	REQUIRE(write(p2c[1], "G", 1) == 1);
	REQUIRE(close(c2p[0]) == 0 && close(p2c[1]) == 0);

	REQUIRE(waitpid(exec_child, &status, 0) == exec_child);
	REQUIRE(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
}

/*
 * 覆盖三条进程组信号路径：CPU 忙等、pipe_read 阻塞、pipe_write 写满阻塞，以及同组 SIG_IGN 存活。
 */
static void test_group_signal_paths(void)
{
	static char fill[2 * PIPE_CAPACITY];
	int pipe_a[2], pipe_b[2], pipe_c[2];
	int status = -1;

	memset(fill, 'P', sizeof(fill));
	REQUIRE(pipe(pipe_a) == 0 && pipe(pipe_b) == 0 && pipe(pipe_c) == 0);

	/* p1（组长）：写 8 KiB 到无人消费的 pipe_a，写满 4 KiB 后阻塞在 pipe_write。 */
	pid_t p1 = fork();
	REQUIRE(p1 >= 0);
	if (!p1) {
		REQUIRE(setpgid(0, 0) == 0);
		close(pipe_a[0]);
		close(pipe_b[0]);
		close(pipe_b[1]);
		close(pipe_c[0]);
		close(pipe_c[1]);
		(void)write(pipe_a[1], fill, sizeof(fill));
		_exit(81);
	}
	REQUIRE(setpgid(p1, p1) == 0);

	/* p2（同组）：阻塞在空的 pipe_b 读端。 */
	pid_t p2 = fork();
	REQUIRE(p2 >= 0);
	if (!p2) {
		char ch;
		REQUIRE(setpgid(0, p1) == 0);
		close(pipe_a[0]);
		close(pipe_a[1]);
		close(pipe_b[1]);
		close(pipe_c[0]);
		close(pipe_c[1]);
		(void)read(pipe_b[0], &ch, 1);
		_exit(82);
	}
	REQUIRE(setpgid(p2, p1) == 0);

	/* p3（同组但忽略 SIGINT）：阻塞在 pipe_c 读端，组广播 SIGINT 后应继续存活。 */
	pid_t p3 = fork();
	REQUIRE(p3 >= 0);
	if (!p3) {
		char ch;
		REQUIRE(setpgid(0, p1) == 0);
		REQUIRE(signal(SIGINT, SIG_IGN) == SIG_DFL);
		close(pipe_a[0]);
		close(pipe_a[1]);
		close(pipe_b[0]);
		close(pipe_b[1]);
		close(pipe_c[1]);
		REQUIRE(read(pipe_c[0], &ch, 1) == 0);
		_exit(45);
	}
	REQUIRE(setpgid(p3, p1) == 0);

	close(pipe_a[1]);
	close(pipe_b[0]);
	close(pipe_c[0]);
	yield_once();

	REQUIRE(kill(-p1, SIGINT) == 0);

	int reaped_sigint = 0;
	for (int i = 0; i < 2; i++) {
		pid_t done = waitpid(-p1, &status, 0);
		REQUIRE(done == p1 || done == p2);
		REQUIRE(WIFSIGNALED(status) && WTERMSIG(status) == SIGINT);
		reaped_sigint++;
	}
	REQUIRE(reaped_sigint == 2);
	REQUIRE(waitpid(p3, &status, WNOHANG) == 0);

	/* 关闭 pipe_c 写端使忽略了 SIGINT 的 p3 正常读到 EOF 退出。 */
	REQUIRE(close(pipe_c[1]) == 0);
	REQUIRE(waitpid(p3, &status, 0) == p3 &&
		WIFEXITED(status) && WEXITSTATUS(status) == 45);
	REQUIRE(waitpid(-p1, &status, 0) == -1 && errno == ECHILD);

	REQUIRE(close(pipe_a[0]) == 0 && close(pipe_b[1]) == 0);
}

/*
 * 验证 TTY 前台进程组交接、僵尸期仍可查询、回收后返回 ESRCH，以及非交互 shell 继承调用者进程组。
 */
static void test_tty_handoff_and_non_tty_shell(void)
{
	int tty = open("/dev/console", O_RDONLY);
	int status = -1;

	REQUIRE(tty >= 0 && isatty(tty) == 1);
	pid_t self_pgid = getpgrp();
	REQUIRE(tcsetpgrp(tty, self_pgid) == 0 && tcgetpgrp(tty) == self_pgid);

	pid_t fg_child = fork();
	REQUIRE(fg_child >= 0);
	if (!fg_child) {
		REQUIRE(setpgid(0, 0) == 0);
		_exit(0);
	}
	REQUIRE(setpgid(fg_child, fg_child) == 0);
	yield_once();

	/* 子进程已进入僵尸态但尚未被 waitpid 回收，其进程组仍然有效。 */
	REQUIRE(tcsetpgrp(tty, fg_child) == 0 && tcgetpgrp(tty) == fg_child);
	REQUIRE(waitpid(fg_child, &status, 0) == fg_child &&
		WIFEXITED(status) && WEXITSTATUS(status) == 0);
	REQUIRE(tcsetpgrp(tty, fg_child) == -1 && errno == ESRCH);
	REQUIRE(tcsetpgrp(tty, self_pgid) == 0 && tcgetpgrp(tty) == self_pgid);
	REQUIRE(close(tty) == 0);

	/* 非交互 shell（stdin 为脚本文件）不新建子进程组，整棵子树可由调用方进程组信号一并终止。 */
	int ready_pipe[2], hold_pipe[2];
	REQUIRE(pipe(ready_pipe) == 0 && pipe(hold_pipe) == 0);

	/* 固定搬到 >= 6 的高编号 fd，避免重定向标准流 0/1/2 时覆盖同步管道端。 */
	const char script[] = "/test/signals hold 6 7 | /test/signals hold 6 7 | /test/signals hold 6 7\n";
	int sfd = open("/tmp/sig-sh.in", O_CREAT | O_TRUNC | O_WRONLY, 0600);
	REQUIRE(sfd >= 0 &&
		write(sfd, script, sizeof(script) - 1) == (ssize_t)(sizeof(script) - 1) &&
		close(sfd) == 0);

	pid_t sh_pid = fork();
	REQUIRE(sh_pid >= 0);
	if (!sh_pid) {
		REQUIRE(setpgid(0, 0) == 0);
		close(ready_pipe[0]);
		close(hold_pipe[1]);
		REQUIRE(dup3(ready_pipe[1], 6, 0) == 6 && close(ready_pipe[1]) == 0);
		REQUIRE(dup3(hold_pipe[0], 7, 0) == 7 && close(hold_pipe[0]) == 0);
		int in = open("/tmp/sig-sh.in", O_RDONLY);
		int out = open("/tmp/sig-sh.out", O_CREAT | O_TRUNC | O_WRONLY, 0600);
		REQUIRE(in >= 0 && out >= 0);
		if (in != STDIN_FILENO) {
			REQUIRE(dup3(in, STDIN_FILENO, 0) == STDIN_FILENO);
			close(in);
		}
		if (out != STDOUT_FILENO) {
			REQUIRE(dup3(out, STDOUT_FILENO, 0) == STDOUT_FILENO);
			close(out);
		}
		REQUIRE(dup3(STDOUT_FILENO, STDERR_FILENO, 0) == STDERR_FILENO);
		char *sh_argv[] = { "/bin/sh", NULL };
		execve(sh_argv[0], sh_argv, NULL);
		_exit(127);
	}
	/* The child sets its own PGID before exec; it may already be running sh. */
	REQUIRE(setpgid(sh_pid, sh_pid) == 0 || (errno == EACCES && getpgid(sh_pid) == sh_pid));
	close(ready_pipe[1]);
	close(hold_pipe[0]);

	char child_ready = 0;
	for (int i = 0; i < 3; i++)
		REQUIRE(read(ready_pipe[0], &child_ready, 1) == 1 && child_ready == 'H');
	REQUIRE(kill(-sh_pid, SIGINT) == 0);
	REQUIRE(waitpid(sh_pid, &status, 0) == sh_pid &&
		WIFSIGNALED(status) && WTERMSIG(status) == SIGINT);

	/* 孙进程也应在同组收到 SIGINT 并释放 ready_pipe 写端，此时读端立即返回 EOF。 */
	REQUIRE(read(ready_pipe[0], &child_ready, 1) == 0);
	REQUIRE(close(ready_pipe[0]) == 0 && close(hold_pipe[1]) == 0);
}

int main(int argc, char **argv)
{
	if (argc == 5 && !strcmp(argv[1], "exec-probe")) {
		int expected_pgid = parse_int(argv[2]);
		int rfd = parse_int(argv[3]);
		int wfd = parse_int(argv[4]);
		struct sigaction oldact;
		sigset_t mask;
		char go = 0;

		REQUIRE(getpgrp() == expected_pgid);
		REQUIRE(sigaction(SIGINT, NULL, &oldact) == 0 && oldact.sa_handler == SIG_IGN);
		REQUIRE(sigprocmask(0, NULL, &mask) == 0 && sigismember(&mask, SIGTERM) == 1);
		REQUIRE(kill(getpid(), SIGINT) == 0);
		REQUIRE(kill(getpid(), SIGTERM) == 0);

		/* 通知父进程已完成 execve 校验，等待父进程测试完 setpgid EACCES 后再解除 SIGTERM 屏蔽。 */
		REQUIRE(write(wfd, "R", 1) == 1);
		REQUIRE(read(rfd, &go, 1) == 1 && go == 'G');

		sigset_t unblock;
		REQUIRE(sigemptyset(&unblock) == 0 && sigaddset(&unblock, SIGTERM) == 0);
		REQUIRE(sigprocmask(SIG_UNBLOCK, &unblock, NULL) == 0);
		_exit(99);
	}

	if (argc == 4 && !strcmp(argv[1], "hold")) {
		int ready_wfd = parse_int(argv[2]);
		int hold_rfd = parse_int(argv[3]);
		char ch;

		REQUIRE(write(ready_wfd, "H", 1) == 1);
		(void)read(hold_rfd, &ch, 1);
		_exit(0);
	}

	test_pgrp_and_exec_inheritance();
	test_group_signal_paths();
	test_tty_handoff_and_non_tty_shell();
	return 0;
}
