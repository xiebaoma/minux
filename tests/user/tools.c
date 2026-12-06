#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define REQUIRE(cond) do { \
	if (!(cond)) { \
		int _cfd = open("/dev/console", O_WRONLY); \
		if (_cfd >= 0) { \
			dprintf(_cfd, "tools fail line %d errno=%d\n", __LINE__, errno); \
			close(_cfd); \
		} \
		_exit(__LINE__ & 0x7f ? (__LINE__ & 0x7f) : 1); \
	} \
} while (0)

static int write_file_str(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);

	if (fd < 0)
		return -1;
	int err = write_all(fd, text, strlen(text));

	if (close(fd) < 0)
		err = -1;
	return err;
}

static ssize_t read_file_str(const char *path, char *buf, size_t cap)
{
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return -1;
	size_t total = 0;

	while (total + 1 < cap) {
		ssize_t n = read(fd, buf + total, cap - 1 - total);

		if (n < 0) {
			close(fd);
			return -1;
		}
		if (n == 0)
			break;
		total += (size_t)n;
	}
	close(fd);
	buf[total] = '\0';
	return (ssize_t)total;
}

/* 运行子命令并捕获标准输出，返回进程退出码。 */
static int run_cmd(char *const argv[], const char *stdin_text, char *out_buf, size_t out_cap)
{
	int in_pipe[2] = { -1, -1 };
	int out_pipe[2] = { -1, -1 };

	if (stdin_text)
		REQUIRE(pipe(in_pipe) == 0);
	if (out_buf)
		REQUIRE(pipe(out_pipe) == 0);

	pid_t pid = fork();

	REQUIRE(pid >= 0);
	if (pid == 0) {
		int null_fd = open("/tmp/tools-err", O_WRONLY | O_CREAT | O_TRUNC, 0644);

		if (stdin_text) {
			close(in_pipe[1]);
			if (in_pipe[0] != STDIN_FILENO) {
				dup3(in_pipe[0], STDIN_FILENO, 0);
				close(in_pipe[0]);
			}
		}
		if (out_buf) {
			close(out_pipe[0]);
			if (out_pipe[1] != STDOUT_FILENO) {
				dup3(out_pipe[1], STDOUT_FILENO, 0);
				close(out_pipe[1]);
			}
		}
		if (null_fd >= 0 && null_fd != STDERR_FILENO) {
			dup3(null_fd, STDERR_FILENO, 0);
			close(null_fd);
		}
		char *envp[] = { "PATH=/bin", NULL };

		execve(argv[0], argv, envp);
		_exit(127);
	}

	if (stdin_text) {
		close(in_pipe[0]);
		REQUIRE(write_all(in_pipe[1], stdin_text, strlen(stdin_text)) == 0);
		close(in_pipe[1]);
	}
	if (out_buf) {
		close(out_pipe[1]);
		size_t pos = 0;

		while (pos + 1 < out_cap) {
			ssize_t n = read(out_pipe[0], out_buf + pos, out_cap - 1 - pos);

			if (n <= 0)
				break;
			pos += (size_t)n;
		}
		out_buf[pos] = '\0';
		close(out_pipe[0]);
	}

	int status = -1;

	REQUIRE(waitpid(pid, &status, 0) == pid && WIFEXITED(status));
	return WEXITSTATUS(status);
}

static void test_mkdir_cp_mv_rm(void)
{
	struct stat st;
	char buf[256];

	/* mkdir 与 mkdir -p（ramfs 与可写 ext2） */
	char *mk1[] = { "/bin/mkdir", "-p", "/tmp/ws/a/b", "/disk/share/probe/tdir/sub", NULL };
	REQUIRE(run_cmd(mk1, NULL, NULL, 0) == 0);
	REQUIRE(stat("/tmp/ws/a/b", &st) == 0 && S_ISDIR(st.st_mode));
	REQUIRE(stat("/disk/share/probe/tdir/sub", &st) == 0 && S_ISDIR(st.st_mode));

	/* mkdir -p 幂等；对已存在普通文件报错 */
	REQUIRE(run_cmd(mk1, NULL, NULL, 0) == 0);
	REQUIRE(write_file_str("/tmp/ws/a/b/f1", "alpha\n") == 0);
	char *mk_bad[] = { "/bin/mkdir", "-p", "/tmp/ws/a/b/f1/child", NULL };
	REQUIRE(run_cmd(mk_bad, NULL, NULL, 0) == 1);

	/* cp 单文件、同文件保护与 cp -r 递归复制 */
	char *cp_same[] = { "/bin/cp", "/tmp/ws/a/b/f1", "/tmp/ws/a/b/f1", NULL };
	REQUIRE(run_cmd(cp_same, NULL, NULL, 0) == 1);
	REQUIRE(read_file_str("/tmp/ws/a/b/f1", buf, sizeof(buf)) == 6 && !strcmp(buf, "alpha\n"));

	char *cp_dir_fail[] = { "/bin/cp", "/tmp/ws/a", "/tmp/ws/a2", NULL };
	REQUIRE(run_cmd(cp_dir_fail, NULL, NULL, 0) == 1);

	char *cp_rec[] = { "/bin/cp", "-r", "/tmp/ws/a", "/tmp/ws/copy", NULL };
	REQUIRE(run_cmd(cp_rec, NULL, NULL, 0) == 0);
	REQUIRE(read_file_str("/tmp/ws/copy/b/f1", buf, sizeof(buf)) == 6 && !strcmp(buf, "alpha\n"));

	/* mv 同卷改名 + 跨挂载点（/tmp <-> /disk）EXDEV 回退复制删除 */
	char *mv_local[] = { "/bin/mv", "/tmp/ws/copy/b/f1", "/tmp/ws/copy/b/f2", NULL };
	REQUIRE(run_cmd(mv_local, NULL, NULL, 0) == 0);
	REQUIRE(stat("/tmp/ws/copy/b/f1", &st) == -1 && errno == ENOENT);
	REQUIRE(read_file_str("/tmp/ws/copy/b/f2", buf, sizeof(buf)) == 6 && !strcmp(buf, "alpha\n"));

	char *mv_cross[] = { "/bin/mv", "/tmp/ws/copy", "/disk/share/probe/tdir/moved", NULL };
	REQUIRE(run_cmd(mv_cross, NULL, NULL, 0) == 0);
	REQUIRE(stat("/tmp/ws/copy", &st) == -1 && errno == ENOENT);
	REQUIRE(read_file_str("/disk/share/probe/tdir/moved/b/f2", buf, sizeof(buf)) == 6 &&
		!strcmp(buf, "alpha\n"));

	/* rm 拒绝无 -r 删除目录，-f 忽略缺失，-rf 清理 ramfs 与 ext2 */
	char *rm_dir_fail[] = { "/bin/rm", "/tmp/ws", NULL };
	REQUIRE(run_cmd(rm_dir_fail, NULL, NULL, 0) == 1);
	char *rm_missing_f[] = { "/bin/rm", "-f", "/tmp/no-such-file", NULL };
	REQUIRE(run_cmd(rm_missing_f, NULL, NULL, 0) == 0);
	char *rm_all[] = { "/bin/rm", "-rf", "/tmp/ws", "/disk/share/probe/tdir", NULL };
	REQUIRE(run_cmd(rm_all, NULL, NULL, 0) == 0);
	REQUIRE(stat("/tmp/ws", &st) == -1 && errno == ENOENT);
	REQUIRE(stat("/disk/share/probe/tdir", &st) == -1 && errno == ENOENT);
}

static void test_head_tail_grep_tee(void)
{
	char out[512];
	char buf[256];
	const char *sample = "one\nTwo\nthree-3\nfour-4\nFIVE-5\nsix\n";

	REQUIRE(write_file_str("/tmp/sample.txt", sample) == 0);

	/* head：文件、管道与 -n 0 */
	char *hd1[] = { "/bin/head", "-n", "2", "/tmp/sample.txt", NULL };
	REQUIRE(run_cmd(hd1, NULL, out, sizeof(out)) == 0);
	REQUIRE(!strcmp(out, "one\nTwo\n"));

	char *hd_pipe[] = { "/bin/head", "-3", NULL };
	REQUIRE(run_cmd(hd_pipe, sample, out, sizeof(out)) == 0);
	REQUIRE(!strcmp(out, "one\nTwo\nthree-3\n"));

	/* tail：末 N 行、+N 起始行、0 行与管道 */
	char *tl1[] = { "/bin/tail", "-n", "2", "/tmp/sample.txt", NULL };
	REQUIRE(run_cmd(tl1, NULL, out, sizeof(out)) == 0);
	REQUIRE(!strcmp(out, "FIVE-5\nsix\n"));

	char *tl_plus[] = { "/bin/tail", "-n", "+5", "/tmp/sample.txt", NULL };
	REQUIRE(run_cmd(tl_plus, NULL, out, sizeof(out)) == 0);
	REQUIRE(!strcmp(out, "FIVE-5\nsix\n"));

	char *tl_pipe[] = { "/bin/tail", "-n", "1", NULL };
	REQUIRE(run_cmd(tl_pipe, sample, out, sizeof(out)) == 0);
	REQUIRE(!strcmp(out, "six\n"));

	/* grep：BRE、-E、-F、-i、-v、-n、-c、-l、-q、多 -e 与退出码 0/1/2 */
	char *gr_ere[] = { "/bin/grep", "-En", "^(three|FIVE)-[0-9]+$", "/tmp/sample.txt", NULL };
	REQUIRE(run_cmd(gr_ere, NULL, out, sizeof(out)) == 0);
	REQUIRE(!strcmp(out, "3:three-3\n5:FIVE-5\n"));

	char *gr_icase[] = { "/bin/grep", "-i", "two", "/tmp/sample.txt", NULL };
	REQUIRE(run_cmd(gr_icase, NULL, out, sizeof(out)) == 0);
	REQUIRE(!strcmp(out, "Two\n"));

	char *gr_fixed[] = { "/bin/grep", "-Fc", "-e", "three-3", "-e", "six", "/tmp/sample.txt", NULL };
	REQUIRE(run_cmd(gr_fixed, NULL, out, sizeof(out)) == 0);
	REQUIRE(!strcmp(out, "2\n"));

	char *gr_inv[] = { "/bin/grep", "-vc", "-", "/tmp/sample.txt", NULL };
	REQUIRE(run_cmd(gr_inv, NULL, out, sizeof(out)) == 0);
	REQUIRE(!strcmp(out, "3\n"));

	char *gr_list[] = { "/bin/grep", "-l", "four", "/tmp/sample.txt", NULL };
	REQUIRE(run_cmd(gr_list, NULL, out, sizeof(out)) == 0);
	REQUIRE(!strcmp(out, "/tmp/sample.txt\n"));

	char *gr_q_hit[] = { "/bin/grep", "-q", "six", "/tmp/sample.txt", NULL };
	REQUIRE(run_cmd(gr_q_hit, NULL, out, sizeof(out)) == 0 && out[0] == '\0');

	char *gr_miss[] = { "/bin/grep", "nomatch", "/tmp/sample.txt", NULL };
	REQUIRE(run_cmd(gr_miss, NULL, out, sizeof(out)) == 1 && out[0] == '\0');

	char *gr_bad[] = { "/bin/grep", "[unclosed", "/tmp/sample.txt", NULL };
	REQUIRE(run_cmd(gr_bad, NULL, out, sizeof(out)) == 2);

	/* tee 覆盖写与 tee -a 追加写 */
	char *tee1[] = { "/bin/tee", "/tmp/tee1", "/tmp/tee2", NULL };
	REQUIRE(run_cmd(tee1, "first\n", out, sizeof(out)) == 0);
	REQUIRE(!strcmp(out, "first\n"));
	REQUIRE(read_file_str("/tmp/tee1", buf, sizeof(buf)) == 6 && !strcmp(buf, "first\n"));
	REQUIRE(read_file_str("/tmp/tee2", buf, sizeof(buf)) == 6 && !strcmp(buf, "first\n"));

	char *tee_a[] = { "/bin/tee", "-a", "/tmp/tee1", NULL };
	REQUIRE(run_cmd(tee_a, "second\n", out, sizeof(out)) == 0);
	REQUIRE(!strcmp(out, "second\n"));
	REQUIRE(read_file_str("/tmp/tee1", buf, sizeof(buf)) == 13 && !strcmp(buf, "first\nsecond\n"));

	/* shell 管道组合：mkdir -p / tee / grep | head / >> / cp / mv / rm -rf */
	const char *script =
		"mkdir -p /disk/share/probe/pipe-demo/sub\n"
		"cat /tmp/sample.txt | grep -E '[0-9]' | head -n 2 | tee /disk/share/probe/pipe-demo/out.txt\n"
		"echo done >> /disk/share/probe/pipe-demo/out.txt\n"
		"cp /disk/share/probe/pipe-demo/out.txt /disk/share/probe/pipe-demo/sub/copy.txt\n"
		"tail -n 2 /disk/share/probe/pipe-demo/sub/copy.txt\n"
		"rm -rf /disk/share/probe/pipe-demo\n";
	char *sh_argv[] = { "/bin/sh", NULL };
	REQUIRE(run_cmd(sh_argv, script, out, sizeof(out)) == 0);
	REQUIRE(!strcmp(out, "three-3\nfour-4\nfour-4\ndone\n"));

	REQUIRE(unlink("/tmp/sample.txt") == 0);
	REQUIRE(unlink("/tmp/tee1") == 0);
	REQUIRE(unlink("/tmp/tee2") == 0);
	(void)unlink("/tmp/tools-err");
}

static void test_ls_lah(void)
{
	char out[2048];

	/* 已知的 ext2 样本可完整校验长格式、UTC 时间和人性化大小。 */
	char *ls_file[] = { "/bin/ls", "-lah", "/disk/share/probe/pattern", NULL };
	REQUIRE(run_cmd(ls_file, NULL, out, sizeof(out)) == 0);
	REQUIRE(!strcmp(out, "-rw-r--r-- 1 root root 18K Nov 14 22:13 "
			     "/disk/share/probe/pattern\n"));

	REQUIRE(mkdir("/tmp/ls-lah", 0755) == 0);
	REQUIRE(write_file_str("/tmp/ls-lah/.hidden", "secret") == 0);
	REQUIRE(write_file_str("/tmp/ls-lah/visible", "shown") == 0);

	char *ls_dir[] = { "/bin/ls", "-lah", "/tmp/ls-lah", NULL };
	REQUIRE(run_cmd(ls_dir, NULL, out, sizeof(out)) == 0);
	REQUIRE(!strncmp(out, "total ", 6));
	REQUIRE(strstr(out, "root root"));
	REQUIRE(strstr(out, " .\n"));
	REQUIRE(strstr(out, " ..\n"));
	REQUIRE(strstr(out, " .hidden\n"));
	REQUIRE(strstr(out, " visible\n"));

	char *ls_plain[] = { "/bin/ls", "/tmp/ls-lah", NULL };
	REQUIRE(run_cmd(ls_plain, NULL, out, sizeof(out)) == 0);
	REQUIRE(!strcmp(out, "visible\n"));
	REQUIRE(unlink("/tmp/ls-lah/.hidden") == 0);
	REQUIRE(unlink("/tmp/ls-lah/visible") == 0);
	REQUIRE(rmdir("/tmp/ls-lah") == 0);
	(void)unlink("/tmp/tools-err");
}

static void test_clear(void)
{
	char out[64];
	char err[128];

	/* 默认输出归位、清屏并清回滚缓冲；-x 保留回滚缓冲。 */
	char *cl_default[] = { "/bin/clear", NULL };
	REQUIRE(run_cmd(cl_default, NULL, out, sizeof(out)) == 0);
	REQUIRE(!strcmp(out, "\033[H\033[2J\033[3J"));

	char *cl_x[] = { "/bin/clear", "-x", NULL };
	REQUIRE(run_cmd(cl_x, NULL, out, sizeof(out)) == 0);
	REQUIRE(!strcmp(out, "\033[H\033[2J"));

	char *cl_end[] = { "/bin/clear", "--", NULL };
	REQUIRE(run_cmd(cl_end, NULL, out, sizeof(out)) == 0);
	REQUIRE(!strcmp(out, "\033[H\033[2J\033[3J"));

	char *cl_x_end[] = { "/bin/clear", "-x", "--", NULL };
	REQUIRE(run_cmd(cl_x_end, NULL, out, sizeof(out)) == 0);
	REQUIRE(!strcmp(out, "\033[H\033[2J"));

	/* 未知选项、孤立 '-' 与多余位置参数均应失败且不污染标准输出。 */
	char *cl_bad_opt[] = { "/bin/clear", "-z", NULL };
	REQUIRE(run_cmd(cl_bad_opt, NULL, out, sizeof(out)) == 1 && out[0] == '\0');
	REQUIRE(read_file_str("/tmp/tools-err", err, sizeof(err)) > 0);
	REQUIRE(!strcmp(err, "usage: /bin/clear [-x]\n"));

	char *cl_extra[] = { "/bin/clear", "extra", NULL };
	REQUIRE(run_cmd(cl_extra, NULL, out, sizeof(out)) == 1 && out[0] == '\0');

	char *cl_dash[] = { "/bin/clear", "-", NULL };
	REQUIRE(run_cmd(cl_dash, NULL, out, sizeof(out)) == 1 && out[0] == '\0');

	/* 标准输出关闭时应报错并返回非零。 */
	pid_t pid = fork();
	REQUIRE(pid >= 0);
	if (pid == 0) {
		int efd = open("/tmp/tools-err", O_WRONLY | O_CREAT | O_TRUNC, 0644);
		REQUIRE(efd >= 0);
		if (efd != STDERR_FILENO) {
			dup3(efd, STDERR_FILENO, 0);
			close(efd);
		}
		close(STDOUT_FILENO);
		char *argv[] = { "/bin/clear", NULL };
		execve(argv[0], argv, NULL);
		_exit(127);
	}
	int status = -1;
	REQUIRE(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 1);
	REQUIRE(read_file_str("/tmp/tools-err", err, sizeof(err)) > 0);
	REQUIRE(strstr(err, "/bin/clear: write <stdout>: ") != NULL);
	(void)unlink("/tmp/tools-err");
}

int main(void)
{
	test_mkdir_cp_mv_rm();
	test_head_tail_grep_tee();
	test_ls_lah();
	test_clear();
	return 0;
}
