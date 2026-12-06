#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../../user/sh_complete.h"
#include "../../user/sh_parse.h"

#define REQUIRE(expr) do { if (!(expr)) _exit(__LINE__); } while (0)

/* 仅测试进程的指定 fd：先短写两个字节，再返回一次 EINTR。 */
static int short_write_fd = -1;
static int write_calls;
ssize_t __real_write(int fd, const void *buf, size_t count);

ssize_t __wrap_write(int fd, const void *buf, size_t count)
{
	if (fd >= 0 && fd == short_write_fd) {
		write_calls++;
		if (write_calls == 1 && count > 2)
			count = 2;
		if (write_calls == 2) {
			errno = EINTR;
			return -1;
		}
	}
	return __real_write(fd, buf, count);
}

static void check_file(const char *path, const char *expected, size_t length)
{
	int fd = open(path, O_RDONLY);
	REQUIRE(fd >= 0);
	char buf[137];
	ssize_t n;
	size_t offset = 0;
	while ((n = read(fd, buf, sizeof(buf))) > 0) {
		REQUIRE((size_t)n <= length - offset);
		for (ssize_t i = 0; i < n; i++)
			REQUIRE(buf[i] == expected[offset++]);
	}
	REQUIRE(n == 0 && offset == length);
	REQUIRE(close(fd) == 0);
}

/* fd 0 继承为输入文件，父进程把捕获文件打开为 fd 1，再 fork/exec。 */
static void check_command(char *const argv[], int expected_status,
			  const char *expected, size_t length)
{
	const char *output = "/tmp/command-output";
	int status = -1;
	REQUIRE(open(output, O_CREAT | O_TRUNC | O_WRONLY, 0600) == STDOUT_FILENO);
	pid_t pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		execve(argv[0], argv, NULL);
		_exit(127);
	}
	REQUIRE(waitpid(pid, &status, 0) == pid);
	REQUIRE(status == (expected_status << 8));
	REQUIRE(close(STDOUT_FILENO) == 0);
	check_file(output, expected, length);
}

/* 构造超过 400 字节的长管道命令行，与原二进制管道脚本在同一次 sh 会话中连续执行。 */
static size_t build_shell_script(char *script, char *expected_long)
{
	size_t pos = 0, exp_len = 0;
	const char prefix[] = "/bin/echo";
	const char tail[] =
		" | /bin/cat > /tmp/long-out\n"
		/* 十段需要九根管道，一次建完会超过每进程 16 个 fd 的上限。 */
		"cat</tmp/binary|cat|cat|cat|cat|cat|cat|cat|cat|cat>/tmp/piped\n"
		"/bin/cat</tmp/piped\n";

	memcpy(script, prefix, sizeof(prefix) - 1);
	pos += sizeof(prefix) - 1;
	for (int i = 0; i < 20; i++) {
		script[pos++] = ' ';
		if (i > 0)
			expected_long[exp_len++] = ' ';
		for (int j = 0; j < 20; j++) {
			char ch = (char)('a' + (i + j) % 26);
			script[pos++] = ch;
			expected_long[exp_len++] = ch;
		}
	}
	expected_long[exp_len++] = '\n';
	REQUIRE(pos > 400);
	memcpy(script + pos, tail, sizeof(tail) - 1);
	pos += sizeof(tail) - 1;
	return exp_len | (pos << 16);
}

static void test_libc_v13(void)
{
	const char bytes[] = { 'a', 0, 'b', 'c', 'b', 0 };
	char copy[16];

	REQUIRE(memchr(bytes, 0, sizeof(bytes)) == bytes + 1);
	REQUIRE(memchr(bytes, 'c', sizeof(bytes)) == bytes + 3);
	REQUIRE(memchr(bytes, 'z', sizeof(bytes)) == NULL);
	REQUIRE(memchr(NULL, 'a', 0) == NULL);
	REQUIRE(strchr("abcb", 'b') != NULL && strchr("abcb", 'b')[1] == 'c');
	REQUIRE(strchr("abcb", '\0') != NULL && *strchr("abcb", '\0') == '\0');
	REQUIRE(strchr("abcb", 'x') == NULL);
	REQUIRE(strrchr("abcb", 'b') != NULL && strrchr("abcb", 'b')[1] == '\0');
	REQUIRE(strrchr("abcb", '\0') != NULL && *strrchr("abcb", '\0') == '\0');
	REQUIRE(strrchr("abcb", 'x') == NULL);
	REQUIRE(strncmp("abcdef", "abcxyz", 3) == 0);
	REQUIRE(strncmp("abcdef", "abcxyz", 4) < 0);
	REQUIRE(strncmp("ab", "ab", 9) == 0);
	REQUIRE(strncmp("x", "y", 0) == 0);
	REQUIRE(strcpy(copy, "minux") == copy && !strcmp(copy, "minux"));

	REQUIRE(environ != NULL && environ[0] == NULL && getenv("PATH") == NULL);
	char *env_probe[] = { "/test/commands", "envcheck", NULL };
	char *probe_envp[] = { "GREET=minux", "EMPTY=", "GREETING=other", NULL };
	pid_t pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		execve(env_probe[0], env_probe, probe_envp);
		_exit(127);
	}
	int status = -1;
	REQUIRE(waitpid(pid, &status, 0) == pid && status == (55 << 8));

	char cwd[32];
	errno = 321;
	REQUIRE(getcwd(cwd, sizeof(cwd)) == cwd && !strcmp(cwd, "/") && errno == 321);
	REQUIRE(getcwd(cwd, 1) == NULL && errno == ERANGE);
	REQUIRE(getcwd(NULL, sizeof(cwd)) == NULL && errno == EFAULT);
	REQUIRE(chdir("/no-such") == -1 && errno == ENOENT);
	REQUIRE(chdir("/init") == -1 && errno == ENOTDIR);
	errno = 654;
	REQUIRE(chdir("/disk/bin") == 0 && errno == 654);
	REQUIRE(getcwd(cwd, sizeof(cwd)) == cwd && !strcmp(cwd, "/disk/bin"));

	int tmp_dfd = open("/tmp", O_RDONLY | O_DIRECTORY);
	REQUIRE(tmp_dfd >= 0);
	int rel_fd = openat(tmp_dfd, "via-openat", O_CREAT | O_TRUNC | O_RDWR, 0600);
	REQUIRE(rel_fd >= 0 && write(rel_fd, "ok", 2) == 2 && close(rel_fd) == 0);
	REQUIRE(fchdir(tmp_dfd) == 0 && getcwd(cwd, sizeof(cwd)) == cwd && !strcmp(cwd, "/tmp"));
	rel_fd = open("via-openat", O_RDONLY);
	REQUIRE(rel_fd >= 0 && read(rel_fd, copy, 2) == 2 && !memcmp(copy, "ok", 2));

	REQUIRE(opendir("/no-such") == NULL && errno == ENOENT);
	REQUIRE(opendir("/init") == NULL && errno == ENOTDIR);
	REQUIRE(fdopendir(-1) == NULL && errno == EBADF);
	REQUIRE(fdopendir(rel_fd) == NULL && errno == ENOTDIR);
	REQUIRE(close(rel_fd) == 0);

	errno = 789;
	DIR *d = opendir("/disk/bin");
	REQUIRE(d != NULL && dirfd(d) >= 0 && errno == 789);
	unsigned int seen = 0;
	struct dirent *ent;
	errno = 0;
	while ((ent = readdir(d)) != NULL) {
		REQUIRE(ent->d_ino != 0);
		if (!strcmp(ent->d_name, "."))
			seen |= 1U;
		else if (!strcmp(ent->d_name, ".."))
			seen |= 2U;
		else if (!strcmp(ent->d_name, "child") && ent->d_type == DT_REG)
			seen |= 4U;
	}
	REQUIRE(errno == 0 && seen == 7U);
	errno = 246;
	REQUIRE(closedir(d) == 0 && errno == 246);

	DIR *td = fdopendir(tmp_dfd);
	REQUIRE(td != NULL && dirfd(td) == tmp_dfd);
	int found_openat = 0;
	while ((ent = readdir(td)) != NULL) {
		if (!strcmp(ent->d_name, "via-openat") && ent->d_type == DT_REG)
			found_openat = 1;
	}
	REQUIRE(found_openat == 1 && closedir(td) == 0);
	REQUIRE(close(tmp_dfd) == -1 && errno == EBADF);
	REQUIRE(chdir("/") == 0);

	/* PATH 未设置时默认查找 /bin；含斜杠路径不经过 PATH。 */
	char **saved_env = environ;
	char *no_path_env[] = { "MINUX=1", NULL };
	environ = no_path_env;
	char *slash_missing[] = { "/no-such/hello", NULL };
	REQUIRE(execvp(slash_missing[0], slash_missing) == -1 && errno == ENOENT);
	REQUIRE(execvp("", slash_missing) == -1 && errno == ENOENT);

	pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		char *hello_args[] = { "hello", "via default PATH\n", NULL };
		REQUIRE(dup3(STDERR_FILENO, STDOUT_FILENO, 0) == STDOUT_FILENO);
		execvp("hello", hello_args);
		_exit(127);
	}
	REQUIRE(waitpid(pid, &status, 0) == pid && status == (37 << 8));

	/* 跳过 ENOENT 与 ENOTDIR，找到 /bin/hello。 */
	char *search_env[] = { "MINUX=1", "PATH=/no-such:/init:/bin", NULL };
	environ = search_env;
	pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		char *hello_args[] = { "hello", "via multi-entry PATH\n", NULL };
		REQUIRE(dup3(STDERR_FILENO, STDOUT_FILENO, 0) == STDOUT_FILENO);
		execvp("hello", hello_args);
		_exit(127);
	}
	REQUIRE(waitpid(pid, &status, 0) == pid && status == (37 << 8));

	/* 非 ENOENT/ENOTDIR 错误在全部候选失败后保留返回。 */
	char *eacces_env[] = { "PATH=/disk:/no-such", NULL };
	environ = eacces_env;
	char *bin_args[] = { "bin", NULL };
	REQUIRE(execvp("bin", bin_args) == -1 && errno == EACCES);

	char *enoexec_env[] = { "PATH=/test:/no-such", NULL };
	environ = enoexec_env;
	char *trunc_args[] = { "truncated", NULL };
	REQUIRE(execvp("truncated", trunc_args) == -1 && errno == ENOEXEC);
	environ = saved_env;
}

static void test_libc_v14(void)
{
	sigset_t set, oldset;

	REQUIRE(WIFEXITED(42 << 8) && WEXITSTATUS(42 << 8) == 42 && !WIFSIGNALED(42 << 8));
	REQUIRE(WIFEXITED(0) && WEXITSTATUS(0) == 0 && !WIFSIGNALED(0));
	REQUIRE(WIFSIGNALED(SIGINT) && WTERMSIG(SIGINT) == SIGINT && !WIFEXITED(SIGINT));
	REQUIRE(!WIFEXITED(0x7f) && !WIFSIGNALED(0x7f));

	errno = 888;
	REQUIRE(sigemptyset(&set) == 0 && set == 0 && errno == 888);
	REQUIRE(sigaddset(&set, SIGINT) == 0 && sigaddset(&set, _NSIG) == 0 && errno == 888);
	REQUIRE(sigismember(&set, SIGINT) == 1 && sigismember(&set, _NSIG) == 1 &&
		sigismember(&set, SIGTERM) == 0 && errno == 888);
	REQUIRE(sigdelset(&set, SIGINT) == 0 && sigismember(&set, SIGINT) == 0 && errno == 888);
	REQUIRE(sigfillset(&set) == 0 && sigismember(&set, 1) == 1 &&
		sigismember(&set, _NSIG) == 1 && errno == 888);

	REQUIRE(sigemptyset(NULL) == -1 && errno == EINVAL);
	errno = 0;
	REQUIRE(sigfillset(NULL) == -1 && errno == EINVAL);
	errno = 0;
	REQUIRE(sigaddset(&set, 0) == -1 && errno == EINVAL);
	errno = 0;
	REQUIRE(sigdelset(&set, _NSIG + 1) == -1 && errno == EINVAL);
	errno = 0;
	REQUIRE(sigismember(&set, -3) == -1 && errno == EINVAL);

	errno = 999;
	REQUIRE(signal(SIGINT, SIG_IGN) == SIG_DFL && errno == 999);
	REQUIRE(signal(SIGINT, SIG_DFL) == SIG_IGN && errno == 999);
	REQUIRE(signal(SIGKILL, SIG_IGN) == SIG_ERR && errno == EINVAL);
	errno = 0;
	REQUIRE(signal(SIGINT, SIG_ERR) == SIG_ERR && errno == EINVAL);
	errno = 0;
	REQUIRE(sigaction(0, NULL, NULL) == -1 && errno == EINVAL);

	REQUIRE(sigemptyset(&set) == 0 && sigaddset(&set, SIGINT) == 0);
	errno = 321;
	REQUIRE(sigprocmask(SIG_BLOCK, &set, &oldset) == 0 && oldset == 0 && errno == 321);
	REQUIRE(kill(getpid(), SIGINT) == 0 && errno == 321);
	sigset_t pending;
	REQUIRE(sigpending(&pending) == 0 && sigismember(&pending, SIGINT) == 1 && errno == 321);
	REQUIRE(signal(SIGINT, SIG_IGN) == SIG_DFL && errno == 321);
	REQUIRE(sigpending(&pending) == 0 && sigismember(&pending, SIGINT) == 0);
	REQUIRE(sigprocmask(SIG_SETMASK, &oldset, NULL) == 0 && errno == 321);
	REQUIRE(signal(SIGINT, SIG_DFL) == SIG_IGN && errno == 321);
	REQUIRE(sigprocmask(99, &set, NULL) == -1 && errno == EINVAL);
	REQUIRE(kill(-99999, 0) == -1 && errno == ESRCH);
	REQUIRE(sigpending(NULL) == -1 && errno == EFAULT);

	errno = 456;
	pid_t self_pgid = getpgrp();
	REQUIRE(self_pgid > 0 && getpgid(0) == self_pgid &&
		getpgid(getpid()) == self_pgid && errno == 456);
	REQUIRE(getpgid(-1) == -1 && errno == EINVAL);
	errno = 0;
	REQUIRE(setpgid(-1, 0) == -1 && errno == EINVAL);

	REQUIRE(isatty(-1) == 0 && errno == EBADF);
	REQUIRE(isatty(STDIN_FILENO) == 0 && errno == ENOTTY);
	errno = 0;
	REQUIRE(tcgetpgrp(STDIN_FILENO) == -1 && errno == ENOTTY);

	int tty = open("/dev/console", O_RDONLY);
	REQUIRE(tty >= 0);
	errno = 654;
	REQUIRE(isatty(tty) == 1 && errno == 654);
	REQUIRE(tcsetpgrp(tty, self_pgid) == 0 && tcgetpgrp(tty) == self_pgid && errno == 654);
	REQUIRE(tcsetpgrp(tty, 0) == -1 && errno == EINVAL);
	REQUIRE(tcsetpgrp(tty, 99999) == -1 && errno == ESRCH);
	REQUIRE(close(tty) == 0);

	int pfd[2];
	REQUIRE(pipe(pfd) == 0);
	pid_t child = fork();
	REQUIRE(child >= 0);
	if (!child) {
		char ch;
		REQUIRE(setpgid(0, 0) == 0 && close(pfd[1]) == 0);
		(void)read(pfd[0], &ch, 1);
		_exit(99);
	}
	REQUIRE(setpgid(child, child) == 0 && close(pfd[0]) == 0);
	int status = -1;
	REQUIRE(waitpid(-child, &status, WNOHANG) == 0);
	REQUIRE(kill(-child, SIGINT) == 0);
	REQUIRE(waitpid(-child, &status, 0) == child);
	REQUIRE(WIFSIGNALED(status) && WTERMSIG(status) == SIGINT && !WIFEXITED(status));
	REQUIRE(close(pfd[1]) == 0);
}

static void test_shell_parser(void)
{
	char line[] = "echo '' \"\" ab\" cd\"'ef' 'x|<>>y'|\"cat\"<'in file'>\"out file\">>app|a|b|c";
	struct pipeline pipeline = { 0 };
	REQUIRE(parse_line(line, &pipeline) == NULL && pipeline.count == 5);

	const struct command *cmd = &pipeline.commands[0];
	REQUIRE(cmd->argc == 5 && cmd->argv[5] == NULL && cmd->nredirects == 0);
	REQUIRE(!strcmp(cmd->argv[0], "echo") && !strcmp(cmd->argv[1], ""));
	REQUIRE(!strcmp(cmd->argv[2], "") && !strcmp(cmd->argv[3], "ab cdef"));
	REQUIRE(!strcmp(cmd->argv[4], "x|<>>y"));

	cmd = &pipeline.commands[1];
	REQUIRE(cmd->argc == 1 && !strcmp(cmd->argv[0], "cat") && cmd->argv[1] == NULL);
	REQUIRE(cmd->nredirects == 3);
	REQUIRE(cmd->redirects[0].target == STDIN_FILENO && !cmd->redirects[0].append &&
		!strcmp(cmd->redirects[0].path, "in file"));
	REQUIRE(cmd->redirects[1].target == STDOUT_FILENO && !cmd->redirects[1].append &&
		!strcmp(cmd->redirects[1].path, "out file"));
	REQUIRE(cmd->redirects[2].target == STDOUT_FILENO && cmd->redirects[2].append &&
		!strcmp(cmd->redirects[2].path, "app"));
	for (size_t i = 2; i < pipeline.count; i++) {
		cmd = &pipeline.commands[i];
		REQUIRE(cmd->argc == 1 && cmd->argv[1] == NULL && cmd->nredirects == 0);
		REQUIRE(cmd->argv[0][0] == 'a' + (int)i - 2 && cmd->argv[0][1] == '\0');
	}
	free_pipeline(&pipeline);

	static const char *const bad_lines[] = {
		"echo hi >>",
		"echo hi >>> out",
		"echo hi > > out",
		">> /tmp/only",
	};
	for (size_t i = 0; i < sizeof(bad_lines) / sizeof(bad_lines[0]); i++) {
		char buf[32];
		strcpy(buf, bad_lines[i]);
		REQUIRE(parse_line(buf, &pipeline) != NULL);
		free_pipeline(&pipeline);
	}
}

static void create_empty_file(const char *path)
{
	int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
	REQUIRE(fd >= 0 && close(fd) == 0);
}

static void test_shell_completion(void)
{
	struct sh_completion comp = { 0 };

	REQUIRE(mkdir("/tmp/tab-unit", 0755) == 0);
	REQUIRE(mkdir("/tmp/tab-unit/subdir", 0755) == 0);
	create_empty_file("/tmp/tab-unit/hello.c");
	create_empty_file("/tmp/tab-unit/prefix-alpha");
	create_empty_file("/tmp/tab-unit/prefix-beta");
	create_empty_file("/tmp/tab-unit/subdir/inside");
	create_empty_file("/tmp/tab-unit/with space.txt");
	create_empty_file("/tmp/tab-unit/.hidden");
	REQUIRE(chdir("/tmp/tab-unit") == 0);

	/* 唯一文件补全并追加空格。 */
	REQUIRE(complete_line("cat he", 6, 6, 511, &comp) == 0);
	REQUIRE(comp.count == 1 && !strcmp(comp.line, "cat hello.c ") && comp.cursor == 12);
	free_completion(&comp);

	/* 唯一目录补全追加斜杠，便于继续补全子路径。 */
	REQUIRE(complete_line("cd su", 5, 5, 511, &comp) == 0);
	REQUIRE(comp.count == 1 && comp.matches[0].is_dir && !strcmp(comp.line, "cd subdir/") &&
		comp.cursor == 10);
	free_completion(&comp);

	/* 子目录内相对路径补全。 */
	REQUIRE(complete_line("cat subdir/in", 13, 13, 511, &comp) == 0);
	REQUIRE(comp.count == 1 && !strcmp(comp.line, "cat subdir/inside ") && comp.cursor == 18);
	free_completion(&comp);

	/* 多个相同前缀项：补齐最长公共前缀并返回全部候选。 */
	REQUIRE(complete_line("cat pr", 6, 6, 511, &comp) == 0);
	REQUIRE(comp.count == 2 && !strcmp(comp.line, "cat prefix-") && comp.cursor == 11);
	REQUIRE(!strcmp(comp.matches[0].name, "prefix-alpha") &&
		!strcmp(comp.matches[1].name, "prefix-beta"));
	free_completion(&comp);

	/* 已经是公共前缀时保持文本不变，仍返回候选列表。 */
	REQUIRE(complete_line("cat prefix-", 11, 11, 511, &comp) == 0);
	REQUIRE(comp.count == 2 && !strcmp(comp.line, "cat prefix-") && comp.cursor == 11);
	free_completion(&comp);

	/* 参数位空前缀列出非隐藏项；显式点前缀才匹配隐藏文件。 */
	REQUIRE(complete_line("cat ", 4, 4, 511, &comp) == 0);
	REQUIRE(comp.count == 5 && !strcmp(comp.line, "cat "));
	free_completion(&comp);
	REQUIRE(complete_line("cat .h", 6, 6, 511, &comp) == 0);
	REQUIRE(comp.count == 1 && !strcmp(comp.line, "cat .hidden ") && comp.cursor == 12);
	free_completion(&comp);

	/* 含空格的文件名自动加引号，已打开引号则正常闭合。 */
	REQUIRE(complete_line("cat wi", 6, 6, 511, &comp) == 0);
	REQUIRE(comp.count == 1 && !strcmp(comp.line, "cat \"with space.txt\" ") &&
		comp.cursor == 21);
	free_completion(&comp);
	REQUIRE(complete_line("cat \"with s", 11, 11, 511, &comp) == 0);
	REQUIRE(comp.count == 1 && !strcmp(comp.line, "cat \"with space.txt\" ") &&
		comp.cursor == 21);
	free_completion(&comp);

	/* 行中补全且后方已有空格时不重复追加空格；支持重定向与管道。 */
	REQUIRE(complete_line("cat he foo", 10, 6, 511, &comp) == 0);
	REQUIRE(comp.count == 1 && !strcmp(comp.line, "cat hello.c foo") && comp.cursor == 11);
	free_completion(&comp);
	REQUIRE(complete_line("cat<he", 6, 6, 511, &comp) == 0);
	REQUIRE(comp.count == 1 && !strcmp(comp.line, "cat<hello.c ") && comp.cursor == 12);
	free_completion(&comp);
	REQUIRE(complete_line("echo hi | cat he", 16, 16, 511, &comp) == 0);
	REQUIRE(comp.count == 1 && !strcmp(comp.line, "echo hi | cat hello.c ") &&
		comp.cursor == 22);
	free_completion(&comp);

	/* 命令位通过 PATH 与内置 cd 补全；空白命令行不做展开。 */
	REQUIRE(complete_line("ec", 2, 2, 511, &comp) == 0);
	REQUIRE(comp.count == 1 && !strcmp(comp.line, "echo ") && comp.cursor == 5);
	free_completion(&comp);
	REQUIRE(complete_line("  ", 2, 2, 511, &comp) == 0);
	REQUIRE(comp.count == 0 && !strcmp(comp.line, "  ") && comp.cursor == 2);
	free_completion(&comp);

	/* 绝对路径与无匹配情况。 */
	REQUIRE(complete_line("cat /tmp/tab-unit/he", 20, 20, 511, &comp) == 0);
	REQUIRE(comp.count == 1 && !strcmp(comp.line, "cat /tmp/tab-unit/hello.c ") &&
		comp.cursor == 26);
	free_completion(&comp);
	REQUIRE(complete_line("cat zzz", 7, 7, 511, &comp) == 0);
	REQUIRE(comp.count == 0 && !strcmp(comp.line, "cat zzz") && comp.cursor == 7);
	free_completion(&comp);

	REQUIRE(chdir("/") == 0);
	REQUIRE(unlink("/tmp/tab-unit/.hidden") == 0);
	REQUIRE(unlink("/tmp/tab-unit/with space.txt") == 0);
	REQUIRE(unlink("/tmp/tab-unit/subdir/inside") == 0);
	REQUIRE(rmdir("/tmp/tab-unit/subdir") == 0);
	REQUIRE(unlink("/tmp/tab-unit/prefix-beta") == 0);
	REQUIRE(unlink("/tmp/tab-unit/prefix-alpha") == 0);
	REQUIRE(unlink("/tmp/tab-unit/hello.c") == 0);
	REQUIRE(rmdir("/tmp/tab-unit") == 0);
}

static void check_script(const char *shell, const char *script, int expected, int limit_fds)
{
	int fd = open("/tmp/script", O_WRONLY | O_TRUNC);
	size_t len = strlen(script);
	REQUIRE(fd >= 0 && write(fd, script, len) == (ssize_t)len && close(fd) == 0);
	pid_t pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		REQUIRE(close(STDIN_FILENO) == 0 && open("/tmp/script", O_RDONLY) == STDIN_FILENO);
		REQUIRE(dup3(STDERR_FILENO, STDOUT_FILENO, 0) == STDOUT_FILENO);
		if (limit_fds) {
			/* 留两个空位：首段能建管并 fork，第二次 pipe 必须返回 EMFILE。 */
			int last = -1;
			while ((fd = open("/tmp/empty", O_RDONLY)) >= 0)
				last = fd;
			REQUIRE(errno == EMFILE && last > 3 && close(last) == 0 && close(last - 1) == 0);
		}
		char *argv[] = { (char *)shell, NULL };
		char *env[] = { "MINUX=1", NULL };
		execve(shell, argv, env);
		_exit(99);
	}
	int status;
	REQUIRE(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == expected);
}

static void test_shell_status(void)
{
	check_script("/bin/sh", "", 0, 0);
	check_script("/bin/sh", "missing | cat\n", 0, 0);
	check_script("/bin/sh", "echo ok | missing\n\n \t\necho |\n", 127, 0);
	check_script("/bin/sh", "missing\necho ok | hello done", 37, 0);
	check_script("/bin/sh", "cd /missing\n", 1, 0);
	check_script("/bin/sh", "cat /tmp/binary | missing | cat\n", 0, 0);
	check_script("/bin/sh", "cat /tmp/binary | cat </missing | cat\n", 0, 0);
	check_script("/bin/sh", "echo ok | /test/commands interrupt\n", 128 + SIGINT, 0);
	/* 首段读终端会一直阻塞，仅关闭剩余管道无法让它退出。 */
	const char *partial = "cat /dev/console | cat | cat\n";
	const char *recover = "cat /dev/console | cat | cat\necho ok | hello done\n";
	check_script("/test/sh", partial, 1, 0);
	check_script("/test/sh", recover, 37, 0);
	check_script("/bin/sh", partial, 1, 1);
	check_script("/bin/sh", recover, 37, 1);
}

static void test_write_all(void)
{
	const char data[] = "A\0BCDEF";
	int fd = open("/tmp/write-all", O_CREAT | O_TRUNC | O_WRONLY, 0600);
	REQUIRE(fd >= 0);
	short_write_fd = fd;
	errno = 123;
	REQUIRE(write_all(fd, data, sizeof(data)) == 0 && errno == 123);
	REQUIRE(write_calls == 3);
	short_write_fd = -1;
	REQUIRE(close(fd) == 0);
	check_file("/tmp/write-all", data, sizeof(data));
	REQUIRE(write_all(fd, data, 1) == -1 && errno == EBADF);
}

static void test_wc_write_failure(void)
{
	pid_t pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		REQUIRE(close(STDIN_FILENO) == 0 && open("/tmp/empty", O_RDONLY) == STDIN_FILENO);
		int err = open("/tmp/wc-err", O_CREAT | O_TRUNC | O_WRONLY, 0600);
		REQUIRE(err == STDOUT_FILENO && dup3(err, STDERR_FILENO, 0) == STDERR_FILENO);
		REQUIRE(close(STDOUT_FILENO) == 0);
		char *argv[] = { "wc", "-l", NULL };
		execvp("wc", argv);
		_exit(127);
	}
	int status;
	REQUIRE(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 1);
	check_file("/tmp/wc-err", "wc: write failed\n", sizeof("wc: write failed\n") - 1);
}

/* 由串口回归启动，让长脚本在正常调度下运行。 */
static void test_pipeline_recovery(void)
{
	enum { rounds = 16 };
	static const char failures[] =
		"cat /tmp/pipeline-empty | missing | cat\n"
		"cat /tmp/pipeline-empty | cat </tmp/pipeline-missing | cat\n";
	static const char diagnostics[] =
		"minux$ sh: cannot execute missing\n"
		"minux$ sh: cannot open /tmp/pipeline-missing\n";
	static const char recovery[] =
		"cat /tmp/pipeline-empty | cat | /test/commands argvcheck "
		"\"hello Minux\" \"\" 'x|<>y' ab\" cd\"\n";
	static const char result[] = "pipeline recovered\n";
	static char expected_err[rounds * (sizeof(diagnostics) - 1) + sizeof("minux$ minux$ ") - 1];

	int fd = open("/tmp/pipeline-empty", O_CREAT | O_TRUNC | O_WRONLY, 0600);
	REQUIRE(fd >= 0 && close(fd) == 0);
	fd = open("/tmp/pipeline-script", O_CREAT | O_TRUNC | O_WRONLY, 0600);
	REQUIRE(fd >= 0);
	/* 32 条失败管道超过 fd 表的容量，最后再执行一条三段管道。 */
	for (int i = 0; i < rounds; i++) {
		REQUIRE(write_all(fd, failures, sizeof(failures) - 1) == 0);
		memcpy(expected_err + i * (sizeof(diagnostics) - 1), diagnostics, sizeof(diagnostics) - 1);
	}
	REQUIRE(write_all(fd, recovery, sizeof(recovery) - 1) == 0 && close(fd) == 0);
	memcpy(expected_err + rounds * (sizeof(diagnostics) - 1), "minux$ minux$ ", sizeof("minux$ minux$ ") - 1);

	REQUIRE(close(STDIN_FILENO) == 0 && open("/tmp/pipeline-script", O_RDONLY) == STDIN_FILENO);
	REQUIRE(close(STDOUT_FILENO) == 0);
	fd = open("/tmp/pipeline-err", O_CREAT | O_TRUNC | O_WRONLY, 0600);
	REQUIRE(fd == STDOUT_FILENO && dup3(fd, STDERR_FILENO, 0) == STDERR_FILENO && close(fd) == 0);
	char *shell[] = { "/bin/sh", NULL };
	check_command(shell, 37, result, sizeof(result) - 1);
	check_file("/tmp/pipeline-err", expected_err, sizeof(expected_err));
}

int main(int argc, char **argv, char **envp)
{
	if (argc == 2 && !strcmp(argv[1], "pipeline-recovery")) {
		test_pipeline_recovery();
		return 0;
	}
	if (argc > 1 && !strcmp(argv[1], "argvcheck")) {
		REQUIRE(argc == 6 && !strcmp(argv[2], "hello Minux") && !strcmp(argv[3], ""));
		REQUIRE(!strcmp(argv[4], "x|<>y") && !strcmp(argv[5], "ab cd"));
		REQUIRE(write_all(STDOUT_FILENO, "pipeline recovered\n", sizeof("pipeline recovered\n") - 1) == 0);
		return 37;
	}
	if (argc == 2 && !strcmp(argv[1], "interrupt")) {
		kill(getpid(), SIGINT);
		return 99;
	}
	if (argc == 2 && !strcmp(argv[1], "envcheck")) {
		REQUIRE(environ == envp);
		REQUIRE(getenv("GREET") != NULL && !strcmp(getenv("GREET"), "minux"));
		REQUIRE(getenv("EMPTY") != NULL && getenv("EMPTY")[0] == '\0');
		REQUIRE(getenv("GREETING") != NULL && !strcmp(getenv("GREETING"), "other"));
		REQUIRE(getenv("GREE") == NULL && getenv("GREET=") == NULL);
		REQUIRE(getenv("") == NULL && getenv(NULL) == NULL);
		return 55;
	}
	/* /test/truncated 的 4 字节后接含 NUL 的文件，最后一次 read 只返回 1 字节。 */
	static char joined[4 + 2 * 4096 + 1]; /* 超过管道容量，要求读写两端同时运行。 */
	char *data = joined + 4;
	size_t length = sizeof(joined) - 4;
	for (size_t i = 0; i < 4; i++)
		joined[i] = "\177ELF"[i];
	for (size_t i = 0; i < length; i++)
		data[i] = (char)(i * 17);

	REQUIRE(open("/test/truncated", O_RDONLY) == STDIN_FILENO);
	int fd = open("/tmp/binary", O_CREAT | O_WRONLY, 0600);
	REQUIRE(fd >= 0 && write(fd, data, length) == (ssize_t)length);
	REQUIRE(close(fd) == 0);
	fd = open("/tmp/empty", O_CREAT | O_WRONLY, 0600);
	REQUIRE(fd >= 0 && close(fd) == 0);

	char *echo[] = { "/bin/echo", "Minux", "", "two words", NULL };
	char *bare_echo[] = { "/bin/echo", NULL };
	char *cat[] = { "/bin/cat", "/test/truncated", "/tmp/empty", "/tmp/binary", NULL };
	char *missing[] = { "/bin/cat", "/missing", "/tmp/binary", NULL };
	char *stdin_cat[] = { "/bin/cat", NULL };
	check_command(echo, 0, "Minux  two words\n", sizeof("Minux  two words\n") - 1);
	check_command(bare_echo, 0, "\n", 1);
	check_command(cat, 0, joined, sizeof(joined));
	check_command(missing, 1, data, length);
	check_command(stdin_cat, 0, "\177ELF", 4);

	static char script[768];
	static char expected_long[512];
	static char actual_long[512];
	size_t sizes = build_shell_script(script, expected_long);
	size_t exp_len = sizes & 0xffff;
	size_t script_len = sizes >> 16;
	static const char redirects[] =
		"cd /tmp\n"
		"echo stale >first-out\n"
		"echo middle | cat >first-out >middle-out | cat >downstream\n"
		"echo upstream | cat <middle-out | cat >middle-in\n"
		"echo first>>append-log\n"
		"echo second | cat >> append-log\n";

	fd = open("/tmp/script", O_WRONLY | O_CREAT | O_TRUNC, 0600);
	REQUIRE(fd >= 0 && write(fd, script, script_len) == (ssize_t)script_len);
	REQUIRE(write(fd, redirects, sizeof(redirects) - 1) == (ssize_t)(sizeof(redirects) - 1));
	REQUIRE(close(fd) == 0 && close(STDIN_FILENO) == 0);
	REQUIRE(open("/tmp/script", O_RDONLY) == STDIN_FILENO);
	fd = open("/tmp/prompts", O_WRONLY | O_CREAT, 0600);
	REQUIRE(fd == STDOUT_FILENO && dup3(fd, STDERR_FILENO, 0) == STDERR_FILENO);
	REQUIRE(close(fd) == 0);
	char *shell[] = { "/bin/sh", NULL };
	check_command(shell, 0, data, length);
	check_file("/tmp/first-out", "", 0);
	check_file("/tmp/middle-out", "middle\n", 7);
	check_file("/tmp/downstream", "", 0);
	check_file("/tmp/middle-in", "middle\n", 7);
	check_file("/tmp/append-log", "first\nsecond\n", 13);

	fd = open("/tmp/long-out", O_RDONLY);
	REQUIRE(fd >= 0);
	REQUIRE(read(fd, actual_long, sizeof(actual_long)) == (ssize_t)exp_len);
	REQUIRE(!memcmp(actual_long, expected_long, exp_len));
	REQUIRE(read(fd, actual_long, 1) == 0 && close(fd) == 0);
	test_libc_v13();
	test_libc_v14();
	test_shell_parser();
	test_shell_completion();
	test_shell_status();
	test_write_all();
	test_wc_write_failure();
	return 0;
}
