#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define REQUIRE(expr) do { if (!(expr)) _exit(__LINE__); } while (0)

struct seen_entry {
	ino_t ino;
	unsigned char type;
	char name[32];
};

/*
 * 测试 cwd/chdir/fchdir/getcwd 往返、跨挂载点 .. 以及 fork 父子 cwd 隔离。
 */
static void test_cwd_and_fork_isolation(void)
{
	char buf[64];

	errno = 111;
	REQUIRE(getcwd(buf, sizeof(buf)) == buf && !strcmp(buf, "/") && errno == 111);
	REQUIRE(chdir("/disk/bin") == 0 && errno == 111);
	REQUIRE(getcwd(buf, sizeof(buf)) == buf && !strcmp(buf, "/disk/bin"));
	REQUIRE(chdir("..") == 0 && getcwd(buf, sizeof(buf)) == buf && !strcmp(buf, "/disk"));
	REQUIRE(chdir("..") == 0 && getcwd(buf, sizeof(buf)) == buf && !strcmp(buf, "/"));
	REQUIRE(chdir("/disk/..") == 0 && getcwd(buf, sizeof(buf)) == buf && !strcmp(buf, "/"));
	REQUIRE(chdir("disk/share/probe") == 0 &&
		getcwd(buf, sizeof(buf)) == buf && !strcmp(buf, "/disk/share/probe"));
	REQUIRE(chdir("../../..") == 0 && getcwd(buf, sizeof(buf)) == buf && !strcmp(buf, "/"));

	REQUIRE(chdir("/disk/bin") == 0);
	pid_t pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		REQUIRE(getcwd(buf, sizeof(buf)) == buf && !strcmp(buf, "/disk/bin"));
		REQUIRE(chdir("/tmp") == 0);
		REQUIRE(getcwd(buf, sizeof(buf)) == buf && !strcmp(buf, "/tmp"));
		_exit(0);
	}
	int status = -1;
	REQUIRE(waitpid(pid, &status, 0) == pid && status == 0);
	REQUIRE(getcwd(buf, sizeof(buf)) == buf && !strcmp(buf, "/disk/bin"));

	int root_fd = open("/", O_RDONLY | O_DIRECTORY);
	REQUIRE(root_fd >= 0);
	REQUIRE(fchdir(root_fd) == 0 && close(root_fd) == 0);
	REQUIRE(getcwd(buf, sizeof(buf)) == buf && !strcmp(buf, "/"));
}

/*
 * 测试相对路径 open/execve 以及 openat(dirfd, ...)。
 */
static void test_relative_open_openat_and_execve(void)
{
	char buf[16];
	int tmp_dfd = open("/tmp", O_RDONLY | O_DIRECTORY);
	REQUIRE(tmp_dfd >= 0);

	REQUIRE(chdir("/disk/bin") == 0);
	int elf_fd = open("child", O_RDONLY);
	REQUIRE(elf_fd >= 0 && read(elf_fd, buf, 4) == 4 && !memcmp(buf, "\177ELF", 4));
	REQUIRE(close(elf_fd) == 0);

	int pat_fd = open("../share/probe/pattern", O_RDONLY);
	REQUIRE(pat_fd >= 0 && read(pat_fd, buf, 4) == 4);
	REQUIRE((unsigned char)buf[0] == 0 && (unsigned char)buf[1] == 17 &&
		(unsigned char)buf[2] == 34 && (unsigned char)buf[3] == 51);
	REQUIRE(close(pat_fd) == 0);

	/* cwd 仍在 /disk/bin 时，通过 tmp_dfd 在 /tmp 下创建并读回文件。 */
	int f = openat(tmp_dfd, "dirs-openat", O_CREAT | O_EXCL | O_RDWR, 0600);
	REQUIRE(f >= 0 && write(f, "openat-ok", 9) == 9 && close(f) == 0);
	REQUIRE(open("dirs-openat", O_RDONLY) == -1 && errno == ENOENT);
	f = openat(tmp_dfd, "dirs-openat", O_RDONLY);
	REQUIRE(f >= 0 && read(f, buf, 9) == 9 && !memcmp(buf, "openat-ok", 9) && close(f) == 0);

	/* 相对路径忽略不了 dirfd，但绝对路径必须忽略无效 dirfd。 */
	f = openat(99, "/tmp/dirs-openat", O_RDONLY);
	REQUIRE(f >= 0 && close(f) == 0);

	/* 在 /disk/bin 下直接用无参相对路径 ./child 执行磁盘程序。 */
	pid_t pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		char *argv[] = { "./child", NULL };
		execve(argv[0], argv, NULL);
		_exit(127);
	}
	int status = -1;
	REQUIRE(waitpid(pid, &status, 0) == pid);
	REQUIRE(status == (42 << 8) || status == (73 << 8));

	REQUIRE(close(tmp_dfd) == 0 && chdir("/") == 0);
}

/*
 * 在跨块 ext2 目录 (/disk/share/many, 38 项) 与可写 ramfs 目录 (/tmp) 上，
 * 用恰好容纳单条记录的缓冲区分批调用 getdents64，并与 opendir/readdir 全量结果逐项比对。
 */
static void verify_batched_directory(const char *path, size_t expected_min, size_t item_buf_size)
{
	struct seen_entry full[44];
	size_t full_count = 0;

	DIR *dir = opendir(path);
	REQUIRE(dir != NULL);
	for (;;) {
		errno = 0;
		struct dirent *ent = readdir(dir);
		if (!ent) {
			REQUIRE(errno == 0);
			break;
		}
		REQUIRE(full_count < sizeof(full) / sizeof(full[0]));
		REQUIRE(strlen(ent->d_name) < sizeof(full[0].name));
		full[full_count].ino = ent->d_ino;
		full[full_count].type = ent->d_type;
		strcpy(full[full_count].name, ent->d_name);
		full_count++;
	}
	REQUIRE(closedir(dir) == 0);
	REQUIRE(full_count >= expected_min);
	REQUIRE(!strcmp(full[0].name, ".") && full[0].type == DT_DIR);
	REQUIRE(!strcmp(full[1].name, "..") && full[1].type == DT_DIR);

	int fd = open(path, O_RDONLY | O_DIRECTORY);
	REQUIRE(fd >= 0);
	unsigned char raw[64] __attribute__((aligned(8)));
	REQUIRE(item_buf_size <= sizeof(raw));

	for (size_t i = 0; i < full_count; i++) {
		size_t cap = i < 2 ? 24 : item_buf_size;
		ssize_t n = getdents64(fd, raw, cap);
		const struct minux_dirent64 *d = (const void *)raw;

		/* 每次只允许读回恰好 1 条目录项。 */
		REQUIRE(n >= 24 && (size_t)n == d->d_reclen);
		REQUIRE((ino_t)d->d_ino == full[i].ino);
		REQUIRE(d->d_type == full[i].type);
		REQUIRE(!strcmp(d->d_name, full[i].name));
	}
	REQUIRE(getdents64(fd, raw, sizeof(raw)) == 0);
	REQUIRE(close(fd) == 0);
}

static void test_batched_getdents_and_shared_cursor(void)
{
	/* /disk/share/many 含 "." + ".." + 36 个 24 字节文件名（reclen = 48），跨越 2 个 ext2 块。 */
	verify_batched_directory("/disk/share/many", 38, 48);

	/* 在 /tmp 创建若干定长文件名（len = 10，reclen = 32），验证 ramfs 单条分批读取。 */
	static const char *const tmp_names[] = {
		"/tmp/batch-item0", "/tmp/batch-item1", "/tmp/batch-item2", "/tmp/batch-item3",
	};
	for (size_t i = 0; i < sizeof(tmp_names) / sizeof(tmp_names[0]); i++) {
		int fd = open(tmp_names[i], O_CREAT | O_TRUNC | O_WRONLY, 0600);
		REQUIRE(fd >= 0 && close(fd) == 0);
	}
	/* 先删掉固定长度以外的测试前序文件影响：/tmp 下已有 dirs-openat (len=11, reclen=32)。 */
	verify_batched_directory("/tmp", 7, 32);

	/* 验证 fork 共享打开目录 fd 的游标：子进程先读 10 项，父进程接着读完剩余 28 项。 */
	int fd = open("/disk/share/many", O_RDONLY | O_DIRECTORY);
	REQUIRE(fd >= 0);
	unsigned char raw[48] __attribute__((aligned(8)));
	pid_t pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		for (int i = 0; i < 10; i++) {
			size_t cap = i < 2 ? 24 : 48;
			ssize_t n = getdents64(fd, raw, cap);
			const struct minux_dirent64 *d = (const void *)raw;
			REQUIRE(n == (ssize_t)cap && d->d_reclen == cap);
		}
		_exit(0);
	}
	int status = -1;
	REQUIRE(waitpid(pid, &status, 0) == pid && status == 0);
	size_t remaining = 0;
	for (;;) {
		ssize_t n = getdents64(fd, raw, 48);
		if (n == 0)
			break;
		const struct minux_dirent64 *d = (const void *)raw;
		REQUIRE(n == 48 && d->d_reclen == 48);
		if (remaining == 0)
			REQUIRE(!strcmp(d->d_name, "entry-08-multi-block-dir"));
		remaining++;
	}
	REQUIRE(remaining == 28);
	REQUIRE(close(fd) == 0);
}

/*
 * 覆盖错误码：ENOENT、ENOTDIR、ERANGE、EINVAL、EBADF、EISDIR、EFAULT、ENAMETOOLONG。
 */
static void test_error_paths(void)
{
	char buf[32];
	char overlong[140];

	memset(overlong, 'a', sizeof(overlong) - 1);
	overlong[0] = '/';
	overlong[sizeof(overlong) - 1] = '\0';

	REQUIRE(chdir("/no-such-dir") == -1 && errno == ENOENT);
	REQUIRE(chdir("") == -1 && errno == ENOENT);
	REQUIRE(chdir("/init") == -1 && errno == ENOTDIR);
	REQUIRE(chdir("/init/sub") == -1 && errno == ENOTDIR);
	REQUIRE(chdir(overlong) == -1 && errno == ENAMETOOLONG);
	REQUIRE(chdir(NULL) == -1 && errno == EFAULT);

	int reg_fd = open("/init", O_RDONLY);
	int dir_fd = open("/disk/bin", O_RDONLY | O_DIRECTORY);
	REQUIRE(reg_fd >= 0 && dir_fd >= 0);

	REQUIRE(fchdir(-1) == -1 && errno == EBADF);
	REQUIRE(fchdir(99) == -1 && errno == EBADF);
	REQUIRE(fchdir(reg_fd) == -1 && errno == ENOTDIR);

	REQUIRE(chdir("/disk/bin") == 0);
	REQUIRE(getcwd(buf, 0) == NULL && errno == ERANGE);
	REQUIRE(getcwd(buf, 9) == NULL && errno == ERANGE);
	REQUIRE(getcwd(NULL, sizeof(buf)) == NULL && errno == EFAULT);
	REQUIRE(chdir("/") == 0);

	REQUIRE(open("/disk/bin", O_WRONLY) == -1 && errno == EISDIR);
	REQUIRE(open("/tmp", O_RDWR) == -1 && errno == EISDIR);
	REQUIRE(open("/tmp", O_RDONLY | O_CREAT, 0600) == -1 && errno == EISDIR);
	REQUIRE(open("/tmp", O_WRONLY | O_TRUNC) == -1 && errno == EISDIR);
	REQUIRE(open("/init", O_RDONLY | O_DIRECTORY) == -1 && errno == ENOTDIR);
	REQUIRE(open("/tmp/bad-dir-creat", O_RDONLY | O_CREAT | O_DIRECTORY, 0600) == -1 &&
		errno == EINVAL);
	REQUIRE(openat(-1, "x", O_RDONLY) == -1 && errno == EBADF);
	REQUIRE(openat(reg_fd, "x", O_RDONLY) == -1 && errno == ENOTDIR);

	REQUIRE(read(dir_fd, buf, sizeof(buf)) == -1 && errno == EISDIR);
	REQUIRE(read(dir_fd, buf, 0) == -1 && errno == EISDIR);
	REQUIRE(write(dir_fd, "x", 1) == -1 && errno == EBADF);

	REQUIRE(getdents64(-1, buf, sizeof(buf)) == -1 && errno == EBADF);
	REQUIRE(getdents64(reg_fd, buf, sizeof(buf)) == -1 && errno == ENOTDIR);
	REQUIRE(getdents64(dir_fd, buf, 23) == -1 && errno == EINVAL);
	REQUIRE(getdents64(dir_fd, NULL, sizeof(buf)) == -1 && errno == EFAULT);

	REQUIRE(close(reg_fd) == 0 && close(dir_fd) == 0);
}

static void test_stat_and_lseek(int writable)
{
	struct stat root_st, disk_st, pat_st, pat_lst, f_st, p0_st, p1_st, p2_st, tty_st;
	char buf[32];
	int pfd[2], pfd2[2];

	errno = 333;
	REQUIRE(stat("/", &root_st) == 0 && errno == 333);
	REQUIRE(stat("/disk", &disk_st) == 0 && errno == 333);
	REQUIRE(S_ISDIR(root_st.st_mode) && S_ISDIR(disk_st.st_mode));
	REQUIRE(root_st.st_dev != disk_st.st_dev && disk_st.st_ino == 2 && disk_st.st_nlink == 5);

	REQUIRE(stat("/disk/share/probe/pattern", &pat_st) == 0);
	REQUIRE(lstat("/disk/share/probe/pattern", &pat_lst) == 0);
	REQUIRE(!memcmp(&pat_st, &pat_lst, sizeof(pat_st)));
	REQUIRE(S_ISREG(pat_st.st_mode) && (pat_st.st_mode & 0777) == 0644);
	REQUIRE(pat_st.st_dev == disk_st.st_dev && pat_st.st_nlink == 1);
	REQUIRE(pat_st.st_size == 17 * 1024 + 37 && pat_st.st_blksize == 1024 &&
		pat_st.st_blocks == 38 && pat_st.st_mtime == 1700000000L);

	int pat_fd = open("/disk/share/probe/pattern", O_RDONLY);
	int probe_dfd = open("/disk/share/probe", O_RDONLY | O_DIRECTORY);
	int tty_fd = open("/dev/console", O_RDONLY);
	REQUIRE(pat_fd >= 0 && probe_dfd >= 0 && tty_fd >= 0);
	REQUIRE(fstat(pat_fd, &f_st) == 0 && !memcmp(&pat_st, &f_st, sizeof(pat_st)));
	REQUIRE(fstatat(probe_dfd, "pattern", &f_st, 0) == 0 &&
		!memcmp(&pat_st, &f_st, sizeof(pat_st)));
	REQUIRE(fstatat(pat_fd, "", &f_st, AT_EMPTY_PATH) == 0 &&
		!memcmp(&pat_st, &f_st, sizeof(pat_st)));
	REQUIRE(chdir("/disk") == 0 &&
		fstatat(AT_FDCWD, "", &f_st, AT_EMPTY_PATH) == 0 &&
		f_st.st_dev == disk_st.st_dev && f_st.st_ino == disk_st.st_ino);
	REQUIRE(chdir("/") == 0);

	REQUIRE(stat("/dev/console", &tty_st) == 0 && S_ISCHR(tty_st.st_mode));
	REQUIRE(fstat(tty_fd, &f_st) == 0 && !memcmp(&tty_st, &f_st, sizeof(tty_st)));

	REQUIRE(pipe(pfd) == 0 && pipe(pfd2) == 0);
	REQUIRE(fstat(pfd[0], &p0_st) == 0 && fstat(pfd[1], &p1_st) == 0);
	REQUIRE(fstat(pfd2[0], &p2_st) == 0);
	REQUIRE(S_ISFIFO(p0_st.st_mode) && !memcmp(&p0_st, &p1_st, sizeof(p0_st)));
	REQUIRE(p0_st.st_dev != root_st.st_dev && p0_st.st_dev != disk_st.st_dev);
	REQUIRE(p0_st.st_ino != p2_st.st_ino && p0_st.st_nlink == 1 && p0_st.st_blksize == 4096);
	REQUIRE(fstatat(pfd[0], "", &f_st, AT_EMPTY_PATH) == 0 &&
		!memcmp(&p0_st, &f_st, sizeof(p0_st)));

	/* stat/fstatat 与 lseek 的错误边界。 */
	REQUIRE(stat("", &f_st) == -1 && errno == ENOENT);
	REQUIRE(stat("/no-such", &f_st) == -1 && errno == ENOENT);
	REQUIRE(stat("/init/", &f_st) == -1 && errno == ENOTDIR);
	REQUIRE(fstatat(pat_fd, "sub", &f_st, 0) == -1 && errno == ENOTDIR);
	REQUIRE(fstat(-1, &f_st) == -1 && errno == EBADF);
	REQUIRE(fstatat(99, "pattern", &f_st, 0) == -1 && errno == EBADF);
	REQUIRE(fstatat(99, "", &f_st, AT_EMPTY_PATH) == -1 && errno == EBADF);
	REQUIRE(fstatat(AT_FDCWD, "/", &f_st, 0x4000) == -1 && errno == EINVAL);
	REQUIRE(stat(NULL, &f_st) == -1 && errno == EFAULT);
	REQUIRE(stat("/", NULL) == -1 && errno == EFAULT);
	REQUIRE(fstat(pat_fd, NULL) == -1 && errno == EFAULT);

	REQUIRE(lseek(-1, 0, SEEK_SET) == -1 && errno == EBADF);
	REQUIRE(lseek(pfd[0], 0, SEEK_SET) == -1 && errno == ESPIPE);
	REQUIRE(lseek(pfd[1], 0, SEEK_CUR) == -1 && errno == ESPIPE);
	REQUIRE(lseek(tty_fd, 0, SEEK_END) == -1 && errno == ESPIPE);
	REQUIRE(lseek(pat_fd, 0, 99) == -1 && errno == EINVAL);
	REQUIRE(lseek(pat_fd, -1, SEEK_SET) == -1 && errno == EINVAL);
	REQUIRE(lseek(pat_fd, -((off_t)pat_st.st_size + 1), SEEK_END) == -1 && errno == EINVAL);
	REQUIRE(lseek(pat_fd, (-9223372036854775807L - 1), SEEK_CUR) == -1 && errno == EINVAL);
	REQUIRE(lseek(pat_fd, 9223372036854775807L, SEEK_END) == -1 && errno == EOVERFLOW);

	REQUIRE(close(pfd[0]) == 0 && close(pfd[1]) == 0);
	REQUIRE(close(pfd2[0]) == 0 && close(pfd2[1]) == 0);
	REQUIRE(close(pat_fd) == 0 && close(probe_dfd) == 0 && close(tty_fd) == 0);

	/* lseek 空洞、fork 共享偏移以及 O_APPEND 原子追加。 */
	int sfd = open("/tmp/seek-append", O_CREAT | O_TRUNC | O_RDWR, 0644);
	REQUIRE(sfd >= 0 && write(sfd, "abcdef", 6) == 6);
	REQUIRE(lseek(sfd, 0, SEEK_CUR) == 6);
	REQUIRE(lseek(sfd, -4, SEEK_END) == 2 && read(sfd, buf, 3) == 3 && !memcmp(buf, "cde", 3));
	REQUIRE(lseek(sfd, 10, SEEK_SET) == 10 && read(sfd, buf, 4) == 0 && lseek(sfd, 0, SEEK_CUR) == 10);
	REQUIRE(write(sfd, "Z", 1) == 1 && lseek(sfd, 0, SEEK_SET) == 0);
	REQUIRE(read(sfd, buf, 11) == 11 && !memcmp(buf, "abcdef\0\0\0\0Z", 11));

	pid_t pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		REQUIRE(lseek(sfd, 2, SEEK_SET) == 2);
		_exit(0);
	}
	int status = -1;
	REQUIRE(waitpid(pid, &status, 0) == pid && status == 0);
	REQUIRE(lseek(sfd, 0, SEEK_CUR) == 2);
	REQUIRE(close(sfd) == 0);

	int afd1 = open("/tmp/append-race", O_CREAT | O_TRUNC | O_RDWR | O_APPEND, 0644);
	int afd2 = open("/tmp/append-race", O_WRONLY | O_APPEND);
	REQUIRE(afd1 >= 0 && afd2 >= 0);
	REQUIRE(write(afd1, "111", 3) == 3 && lseek(afd1, 0, SEEK_SET) == 0);
	/* O_APPEND 不影响读取位置，但写操作必须跳回当前文件尾。 */
	REQUIRE(read(afd1, buf, 2) == 2 && !memcmp(buf, "11", 2) && lseek(afd1, 0, SEEK_CUR) == 2);
	REQUIRE(write(afd2, "222", 3) == 3);
	REQUIRE(lseek(afd1, 0, SEEK_SET) == 0 && write(afd1, "333", 3) == 3);
	REQUIRE(lseek(afd1, 0, SEEK_CUR) == 9);

	pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		for (int i = 0; i < 8; i++)
			REQUIRE(write(afd2, "C", 1) == 1);
		_exit(0);
	}
	for (int i = 0; i < 8; i++)
		REQUIRE(write(afd1, "P", 1) == 1);
	REQUIRE(waitpid(pid, &status, 0) == pid && status == 0);
	REQUIRE(fstat(afd1, &f_st) == 0 && f_st.st_size == 25 && f_st.st_blocks == 1);
	REQUIRE(lseek(afd1, 0, SEEK_SET) == 0 && read(afd1, buf, 9) == 9 &&
		!memcmp(buf, "111222333", 9));
	int c_cnt = 0, p_cnt = 0;
	REQUIRE(read(afd1, buf, 16) == 16);
	for (int i = 0; i < 16; i++) {
		if (buf[i] == 'C')
			c_cnt++;
		else if (buf[i] == 'P')
			p_cnt++;
	}
	REQUIRE(c_cnt == 8 && p_cnt == 8);
	REQUIRE(close(afd1) == 0 && close(afd2) == 0);

	if (writable) {
		int efd = open("/disk/share/probe/ext2-append", O_CREAT | O_EXCL | O_RDWR | O_APPEND, 0644);
		REQUIRE(efd >= 0 && fstat(efd, &f_st) == 0 && f_st.st_size == 0 && f_st.st_blocks == 0);
		REQUIRE(write(efd, "alpha", 5) == 5);
		REQUIRE(fstat(efd, &f_st) == 0 && f_st.st_size == 5 && f_st.st_blocks == 2);
		REQUIRE(lseek(efd, 0, SEEK_SET) == 0 && write(efd, "-beta", 5) == 5);
		REQUIRE(lseek(efd, 0, SEEK_SET) == 0 && read(efd, buf, 16) == 10 &&
			!memcmp(buf, "alpha-beta", 10));
		REQUIRE(close(efd) == 0);
	}
}

static void test_ramfs_mutations_user(void)
{
	static const char moved_long[] = "/tmp/u-b/user-renamed-directory-past-32-bytes-inline";
	struct stat st, st_b;
	char cwd[96], buf[16];

	errno = 444;
	REQUIRE(mkdir("/tmp/u-a", 0755) == 0 && errno == 444);
	int a_dfd = open("/tmp/u-a", O_RDONLY | O_DIRECTORY);
	REQUIRE(a_dfd >= 0);
	REQUIRE(mkdirat(a_dfd, "nested", 0700) == 0 && mkdir("/tmp/u-b", 0755) == 0);
	REQUIRE(stat("/tmp/u-a", &st) == 0 && S_ISDIR(st.st_mode) && st.st_nlink == 3);

	/* 建删目录与错误路径。 */
	REQUIRE(mkdir("", 0755) == -1 && errno == ENOENT);
	REQUIRE(mkdir("/tmp/u-a", 0755) == -1 && errno == EEXIST);
	REQUIRE(mkdir("/init/sub", 0755) == -1 && errno == ENOTDIR);
	REQUIRE(rmdir("/tmp/u-a") == -1 && errno == ENOTEMPTY);
	REQUIRE(unlink("/tmp/u-a") == -1 && errno == EISDIR);
	REQUIRE(unlinkat(AT_FDCWD, "/tmp/u-a", 0x4000) == -1 && errno == EINVAL);
	REQUIRE(rmdir("/disk") == -1 && errno == EBUSY);
	REQUIRE(rename("/tmp/u-a", "/disk/u-a") == -1 && errno == EXDEV);
	REQUIRE(rename("/tmp/u-a", "/tmp/u-a/nested/loop") == -1 && errno == EINVAL);

	/* 打开中文件跨父子进程 unlink 后继续读写并延迟回收。 */
	int ufd = openat(a_dfd, "ephemeral", O_CREAT | O_EXCL | O_RDWR, 0644);
	REQUIRE(ufd >= 0 && write(ufd, "init-", 5) == 5);
	REQUIRE(unlinkat(a_dfd, "ephemeral", 0) == 0);
	REQUIRE(openat(a_dfd, "ephemeral", O_RDONLY) == -1 && errno == ENOENT);
	REQUIRE(fstat(ufd, &st) == 0 && st.st_nlink == 0 && st.st_size == 5);
	pid_t pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		REQUIRE(write(ufd, "child", 5) == 5);
		_exit(0);
	}
	int status = -1;
	REQUIRE(waitpid(pid, &status, 0) == pid && status == 0);
	REQUIRE(lseek(ufd, 0, SEEK_SET) == 0 && read(ufd, buf, 10) == 10 &&
		!memcmp(buf, "init-child", 10));
	REQUIRE(close(ufd) == 0);

	/* 重命名覆盖正在打开的目标文件，旧句柄保持旧内容，新路径看到新内容。 */
	int src = open("/tmp/u-a/src-file", O_CREAT | O_EXCL | O_WRONLY, 0644);
	int victim = open("/tmp/u-b/victim-file", O_CREAT | O_EXCL | O_RDWR, 0644);
	REQUIRE(src >= 0 && victim >= 0);
	REQUIRE(write(src, "replacement", 11) == 11 && close(src) == 0);
	REQUIRE(write(victim, "original", 8) == 8);
	REQUIRE(renameat2(a_dfd, "src-file", AT_FDCWD, "/tmp/u-b/victim-file",
			  RENAME_NOREPLACE) == -1 && errno == EEXIST);
	REQUIRE(renameat(a_dfd, "src-file", AT_FDCWD, "/tmp/u-b/victim-file") == 0);
	REQUIRE(openat(a_dfd, "src-file", O_RDONLY) == -1 && errno == ENOENT);
	REQUIRE(lseek(victim, 0, SEEK_SET) == 0 && read(victim, buf, 8) == 8 &&
		!memcmp(buf, "original", 8));
	int rep = open("/tmp/u-b/victim-file", O_RDONLY);
	REQUIRE(rep >= 0 && read(rep, buf, 11) == 11 && !memcmp(buf, "replacement", 11));
	REQUIRE(close(rep) == 0 && close(victim) == 0);
	REQUIRE(remove("/tmp/u-b/victim-file") == 0);

	/* 进程位于目录中时：重命名实时更新 getcwd；目录被删后 getcwd 与新建均返回 ENOENT。 */
	REQUIRE(chdir("/tmp/u-a/nested") == 0);
	REQUIRE(mkdir(moved_long, 0755) == 0);
	REQUIRE(rename("/tmp/u-a/nested", moved_long) == 0);
	REQUIRE(stat("/tmp/u-a", &st) == 0 && st.st_nlink == 2);
	REQUIRE(stat("/tmp/u-b", &st_b) == 0 && st_b.st_nlink == 3);
	REQUIRE(getcwd(cwd, sizeof(cwd)) == cwd && !strcmp(cwd, moved_long));
	REQUIRE(rmdir(moved_long) == 0);
	REQUIRE(getcwd(cwd, sizeof(cwd)) == NULL && errno == ENOENT);
	REQUIRE(open("cannot-create", O_CREAT | O_WRONLY, 0644) == -1 && errno == ENOENT);
	REQUIRE(mkdir("cannot-mkdir", 0755) == -1 && errno == ENOENT);
	REQUIRE(chdir("..") == 0 && getcwd(cwd, sizeof(cwd)) == cwd && !strcmp(cwd, "/tmp/u-b"));
	REQUIRE(chdir("/") == 0 && close(a_dfd) == 0);

	/* 边枚举边删除多批次目录项（模拟 rm -r），验证单调游标不漏项。 */
	for (int i = 0; i < 40; i++) {
		char entry_path[48] = "/tmp/u-a/batch-item-00";
		entry_path[20] = '0' + i / 10;
		entry_path[21] = '0' + i % 10;
		int f = open(entry_path, O_CREAT | O_EXCL | O_WRONLY, 0644);
		REQUIRE(f >= 0 && close(f) == 0);
	}
	DIR *d = opendir("/tmp/u-a");
	REQUIRE(d != NULL);
	int unlinked = 0;
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, ".."))
			continue;
		REQUIRE(unlinkat(dirfd(d), ent->d_name, 0) == 0);
		unlinked++;
	}
	REQUIRE(closedir(d) == 0 && unlinked == 40);
	errno = 777;
	REQUIRE(remove("/tmp/u-a") == 0 && errno == 777);
	REQUIRE(remove("/tmp/u-b") == 0 && errno == 777);
}

static void test_ext2_dir_ops_user(void)
{
	struct stat st;
	char buf[16], cwd[64];

	REQUIRE(mkdir("/disk/share/probe/ext2-dir", 0755) == 0);
	REQUIRE(mkdir("/disk/share/probe/ext2-dir/sub", 0700) == 0);
	REQUIRE(stat("/disk/share/probe/ext2-dir", &st) == 0 && S_ISDIR(st.st_mode) && st.st_nlink == 3);
	REQUIRE(rmdir("/disk/share/probe/ext2-dir") == -1 && errno == ENOTEMPTY);

	int fd = open("/disk/share/probe/ext2-dir/sub/temp", O_CREAT | O_EXCL | O_RDWR, 0644);
	REQUIRE(fd >= 0 && write(fd, "hello", 5) == 5);
	REQUIRE(unlink("/disk/share/probe/ext2-dir/sub/temp") == 0);
	REQUIRE(fstat(fd, &st) == 0 && st.st_nlink == 0 && st.st_size == 5);
	REQUIRE(write(fd, "-ext2", 5) == 5 && lseek(fd, 0, SEEK_SET) == 0);
	REQUIRE(read(fd, buf, 10) == 10 && !memcmp(buf, "hello-ext2", 10));
	REQUIRE(close(fd) == 0);

	REQUIRE(chdir("/disk/share/probe/ext2-dir/sub") == 0);
	REQUIRE(rename("/disk/share/probe/ext2-dir/sub", "/disk/share/probe/ext2-moved") == 0);
	REQUIRE(getcwd(cwd, sizeof(cwd)) == cwd && !strcmp(cwd, "/disk/share/probe/ext2-moved"));
	REQUIRE(chdir("..") == 0 && getcwd(cwd, sizeof(cwd)) == cwd &&
		!strcmp(cwd, "/disk/share/probe"));
	REQUIRE(chdir("/disk/share/probe/ext2-moved") == 0);
	REQUIRE(rmdir("/disk/share/probe/ext2-moved") == 0);
	REQUIRE(getcwd(cwd, sizeof(cwd)) == NULL && errno == ENOENT);
	REQUIRE(stat(".", &st) == 0 && S_ISDIR(st.st_mode) && st.st_nlink == 0);
	REQUIRE(open("x", O_CREAT | O_RDWR, 0644) == -1 && errno == ENOENT);
	REQUIRE(chdir("/") == 0);
	REQUIRE(rmdir("/disk/share/probe/ext2-dir") == 0);
}

static void test_ext2_create(void)
{
	char buf[16];
	int fd = open("/disk/created-root", O_CREAT | O_EXCL | O_RDWR | O_TRUNC, 0644);

	REQUIRE(fd >= 0 && read(fd, buf, sizeof(buf)) == 0);
	REQUIRE(write(fd, "root", 4) == 4 && close(fd) == 0);
	REQUIRE(open("/disk/created-root", O_CREAT | O_EXCL | O_RDWR, 0644) == -1 && errno == EEXIST);
	fd = open("/disk/created-root", O_CREAT | O_RDONLY, 0644);
	REQUIRE(fd >= 0 && read(fd, buf, sizeof(buf)) == 4 && !memcmp(buf, "root", 4));
	REQUIRE(close(fd) == 0);

	int dir = open("/disk/share/probe", O_RDONLY | O_DIRECTORY);
	REQUIRE(dir >= 0);
	fd = openat(dir, "created-child", O_CREAT | O_EXCL | O_WRONLY, 0644);
	REQUIRE(fd >= 0 && write(fd, "child", 5) == 5 && close(fd) == 0);
	REQUIRE(openat(dir, "created-child", O_CREAT | O_EXCL | O_RDWR, 0644) == -1 && errno == EEXIST);
	fd = openat(dir, "created-child", O_RDONLY);
	REQUIRE(fd >= 0 && read(fd, buf, sizeof(buf)) == 5 && !memcmp(buf, "child", 5));
	REQUIRE(close(fd) == 0 && close(dir) == 0);
}

static void test_ext2_truncate(void)
{
	static const char path[] = "/disk/share/probe/pattern";
	char buf[16];
	int old = open(path, O_RDONLY);

	REQUIRE(old >= 0 && read(old, buf, 4) == 4);
	int writer = open(path, O_WRONLY | O_TRUNC);
	REQUIRE(writer >= 0 && read(old, buf, sizeof(buf)) == 0);
	int reader = open(path, O_RDONLY);
	REQUIRE(reader >= 0 && read(reader, buf, sizeof(buf)) == 0);
	REQUIRE(write(writer, "short", 5) == 5 && close(writer) == 0);
	REQUIRE(read(reader, buf, sizeof(buf)) == 5 && !memcmp(buf, "short", 5));
	REQUIRE(read(reader, buf, sizeof(buf)) == 0 && close(reader) == 0 && close(old) == 0);
}

static int listing_has(const char *text, size_t size, const char *name)
{
	size_t start = 0, len = strlen(name);

	for (size_t i = 0; i < size; i++) {
		if (text[i] != '\n')
			continue;
		if (i - start == len && !memcmp(text + start, name, len))
			return 1;
		start = i + 1;
	}
	return 0;
}

/*
 * 测试 execvp 的 PATH 查找、斜杠直达、缺失命令 errno，以及 shell 中 cd/pwd/ls 组合。
 */
static void test_execvp_and_shell(int writable)
{
	char **saved = environ;
	char *args_missing[] = { "no-such-command", NULL };
	char *slash_missing[] = { "./no-such-command", NULL };
	char *search_env[] = { "PATH=/absent:/init:/disk/bin:/bin", NULL };

	environ = search_env;
	REQUIRE(execvp(args_missing[0], args_missing) == -1 && errno == ENOENT);
	REQUIRE(execvp(slash_missing[0], slash_missing) == -1 && errno == ENOENT);

	/* 经多段 PATH 找到 /disk/bin/child（无参模式返回 42 或 73）。 */
	pid_t pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		char *child_argv[] = { "child", NULL };
		execvp("child", child_argv);
		_exit(127);
	}
	int status = -1;
	REQUIRE(waitpid(pid, &status, 0) == pid);
	REQUIRE(status == (42 << 8) || status == (73 << 8));

	/* 运行非交互 shell，覆盖路径查找、跨挂载点和 ext2 重定向。 */
	static const char script[] =
		"cd /disk/bin\n"
		"pwd\n"
		"ls\n"
		"echo ok\n"
		"cd /disk/..\n"
		"pwd\n";
	static const char extra[] =
		"echo longer contents > /disk/share/probe/shell-out\n"
		"ls /disk\n"
		"ls /disk/share/probe\n"
		"cat /disk/share/probe/shell-out\n"
		"echo short > /disk/share/probe/shell-out\n"
		"echo appended>> /disk/share/probe/shell-out\n"
		"cat /disk/share/probe/shell-out\n";
	static const char expected[] =
		"/disk/bin\n"
		"child\n"
		"ok\n"
		"/\n";
	int sfd = open("/tmp/dirs-sh.in", O_CREAT | O_TRUNC | O_WRONLY, 0600);
	REQUIRE(sfd >= 0 && write(sfd, script, sizeof(script) - 1) == (ssize_t)(sizeof(script) - 1));
	if (writable)
		REQUIRE(write(sfd, extra, sizeof(extra) - 1) == (ssize_t)(sizeof(extra) - 1));
	REQUIRE(close(sfd) == 0);

	pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		int in = open("/tmp/dirs-sh.in", O_RDONLY);
		int out = open("/tmp/dirs-sh.out", O_CREAT | O_TRUNC | O_WRONLY, 0600);
		int err = open("/tmp/dirs-sh.err", O_CREAT | O_TRUNC | O_WRONLY, 0600);
		REQUIRE(in >= 0 && out >= 0 && err >= 0);
		if (in != STDIN_FILENO) {
			REQUIRE(dup3(in, STDIN_FILENO, 0) == STDIN_FILENO);
			close(in);
		}
		if (out != STDOUT_FILENO) {
			REQUIRE(dup3(out, STDOUT_FILENO, 0) == STDOUT_FILENO);
			close(out);
		}
		if (err != STDERR_FILENO) {
			REQUIRE(dup3(err, STDERR_FILENO, 0) == STDERR_FILENO);
			close(err);
		}
		char *sh_argv[] = { "sh", NULL };
		char *sh_env[] = { "PATH=/bin", NULL };
		environ = sh_env;
		execvp("sh", sh_argv);
		_exit(127);
	}
	REQUIRE(waitpid(pid, &status, 0) == pid && status == 0);

	char actual[512];
	int ofd = open("/tmp/dirs-sh.out", O_RDONLY);
	REQUIRE(ofd >= 0);
	ssize_t n = read(ofd, actual, sizeof(actual));
	REQUIRE(n >= (ssize_t)(sizeof(expected) - 1) && n < (ssize_t)sizeof(actual));
	REQUIRE(!memcmp(actual, expected, sizeof(expected) - 1));
	if (writable) {
		static const char contents[] = "longer contents\nshort\nappended\n";
		size_t size = sizeof(contents) - 1;

		REQUIRE((size_t)n >= sizeof(expected) - 1 + size);
		REQUIRE(!memcmp(actual + n - size, contents, size));
		REQUIRE(listing_has(actual, n - size, "created-root") &&
			listing_has(actual, n - size, "created-child") &&
			listing_has(actual, n - size, "shell-out"));
	} else {
		REQUIRE(n == (ssize_t)(sizeof(expected) - 1));
	}
	REQUIRE(close(ofd) == 0);

	environ = saved;
}

int main(int argc, char **argv)
{
	int writable = argc == 2 && !strcmp(argv[1], "--writable-disk");

	test_cwd_and_fork_isolation();
	test_relative_open_openat_and_execve();
	test_batched_getdents_and_shared_cursor();
	test_error_paths();
	test_stat_and_lseek(writable);
	test_ramfs_mutations_user();
	if (writable) {
		test_ext2_create();
		test_ext2_truncate();
		test_ext2_dir_ops_user();
	}
	test_execvp_and_shell(writable);
	return 0;
}
