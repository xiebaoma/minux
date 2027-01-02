#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define REQUIRE(expr) do { if (!(expr)) _exit(__LINE__); } while (0)
#define NFILES 84
#define NAME_LEN 100
#define PIECE 1536

static void make_name(char *name, int i)
{
	memset(name, 'x', NAME_LEN);
	name[0] = '0' + i / 10;
	name[1] = '0' + i % 10;
	name[NAME_LEN] = 0;
}

static void write_pair(const char *name, int shared)
{
	int fd = open(name, O_RDWR | (shared ? 0 : O_APPEND));
	int other = shared ? fd : open(name, O_WRONLY | O_APPEND);
	char part[PIECE];

	REQUIRE(fd >= 0 && other >= 0);
	pid_t pid = fork();
	REQUIRE(pid >= 0);
	memset(part, pid ? 'P' : 'C', sizeof(part));
	REQUIRE(write(pid ? fd : other, part, sizeof(part)) == PIECE);
	if (!pid)
		_exit(0);
	int status;

	REQUIRE(waitpid(pid, &status, 0) == pid && status == 0);
	if (shared)
		REQUIRE(lseek(fd, 0, SEEK_CUR) == 2 * PIECE);
	else
		REQUIRE(!close(other));
	REQUIRE(!close(fd));
}

static void verify_file(const char *name, int i)
{
	struct stat st;
	char data[2 * PIECE];
	int fd = open(name, O_RDONLY);
	int len = i == 0 ? 5 : i <= 2 ? 2 * PIECE : 0;

	REQUIRE(fd >= 0 && !fstat(fd, &st) && st.st_ino == (ino_t)i + 2);
	REQUIRE(S_ISREG(st.st_mode) && st.st_size == len && st.st_nlink == 1);
	REQUIRE(lseek(fd, 0, SEEK_END) == len && !lseek(fd, 0, SEEK_SET));
	REQUIRE(read(fd, data, sizeof(data)) == len && read(fd, data, 1) == 0);
	if (!i)
		REQUIRE(!memcmp(data, "heLLo", 5));
	else if (i <= 2) {
		REQUIRE((data[0] == 'P' && data[PIECE] == 'C') ||
			(data[0] == 'C' && data[PIECE] == 'P'));
		for (int j = 0; j < len; j++)
			REQUIRE(data[j] == data[j < PIECE ? 0 : PIECE]);
	}
	REQUIRE(!close(fd));
}

static void enumerate(int count)
{
	unsigned char raw[120] __attribute__((aligned(8)));
	const struct minux_dirent64 *d = (const void *)raw;
	int fd = open(".", O_DIRECTORY);
	char name[NAME_LEN + 1];

	REQUIRE(fd >= 0 && getdents64(fd, raw, 23) == -1 && errno == EINVAL);
	REQUIRE(getdents64(fd, raw, 24) == 24 && !strcmp(d->d_name, ".") && d->d_off == 1);
	REQUIRE(getdents64(fd, raw, 24) == 24 && !strcmp(d->d_name, "..") && d->d_off == 2);
	REQUIRE(getdents64(fd, raw, 119) == -1 && errno == EINVAL);
	for (int i = 0; i < count; i++) {
		make_name(name, i);
		REQUIRE(getdents64(fd, raw, sizeof(raw)) == 120 && d->d_reclen == 120);
		REQUIRE(!strcmp(name, d->d_name) && d->d_ino == (ino_t)i + 2 && d->d_type == DT_REG);
		REQUIRE(d->d_off == 2 + (i / 36) * 4096 + (i % 36 + 1) * 112);
	}
	REQUIRE(getdents64(fd, raw, sizeof(raw)) == 0 && !close(fd));
}

static void lifecycle(void)
{
	struct stat st, original;
	char buf[16];

	REQUIRE(!mkdir("a", 0750) && mkdir("a", 0755) == -1 && errno == EEXIST);
	int dir = open("a", O_DIRECTORY);

	REQUIRE(dir >= 0 && !mkdirat(dir, "b", 0700));
	REQUIRE(!fstat(dir, &st) && st.st_nlink == 3 && st.st_mode == (S_IFDIR | 0750));
	REQUIRE(unlink("a") == -1 && errno == EISDIR);
	REQUIRE(rmdir("/disk") == -1 && errno == EBUSY);
	int old = openat(dir, "b/data", O_CREAT | O_RDWR, 0644);

	REQUIRE(old >= 0 && write(old, "abcdef", 6) == 6 && !fstat(old, &original));
	REQUIRE(rmdir("a/b/data") == -1 && errno == ENOTDIR);
	REQUIRE(unlink("a/b/data/") == -1 && errno == ENOTDIR);
	REQUIRE(open("a/b/data", O_RDONLY | O_TRUNC) == -1 && errno == EINVAL);
	REQUIRE(open("a/b/data", O_CREAT | O_EXCL | O_WRONLY | O_TRUNC, 0644) == -1 &&
		errno == EEXIST && !fstat(old, &st) && st.st_size == 6);
	for (int i = 0; i < 2; i++) {
		int fresh = open("a/b/data", O_WRONLY | O_TRUNC);

		REQUIRE(fresh >= 0 && !lseek(fresh, 0, SEEK_CUR) && !close(fresh));
		REQUIRE(!fstat(old, &st) && st.st_ino == original.st_ino && !st.st_size &&
			lseek(old, 0, SEEK_CUR) == 6);
	}
	REQUIRE(write(old, "x", 1) == 1 && !lseek(old, 0, SEEK_SET));
	REQUIRE(read(old, buf, sizeof(buf)) == 7 && !memcmp(buf, "\0\0\0\0\0\0x", 7));
	int other = open("a/b/data", O_RDONLY);

	REQUIRE(other >= 0 && dup2(old, 15) == 15 && !unlinkat(dir, "b/data", 0));
	REQUIRE(!fstat(old, &st) && !st.st_nlink && !close(old));
	REQUIRE(stat("a/b/data", &st) == -1 && errno == ENOENT);
	int fresh = open("a/b/data", O_CREAT | O_EXCL | O_RDWR, 0644);

	REQUIRE(fresh >= 0 && !fstat(fresh, &st) && st.st_ino != original.st_ino);
	REQUIRE(write(fresh, "keep", 4) == 4 && !close(fresh));
	REQUIRE(write(15, "y", 1) == 1 && read(other, buf, sizeof(buf)) == 8 &&
		!memcmp(buf + 6, "xy", 2) && !close(other));
	int gate[2];

	REQUIRE(!pipe(gate));
	pid_t pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		REQUIRE(!close(gate[1]) && read(gate[0], buf, 1) == 1);
		REQUIRE(write(15, "z", 1) == 1 && !fstat(15, &st) && st.st_size == 9);
		_exit(0); /* 子进程退出归还旧文件的最后一个引用。 */
	}
	int status;

	REQUIRE(!close(15) && !close(gate[0]) && write(gate[1], "!", 1) == 1 && !close(gate[1]));
	REQUIRE(waitpid(pid, &status, 0) == pid && !status && !close(dir));
	/* 无父进程的最后一个用户任务退出后，只剩 idle。 */
	int orphan = open("exit", O_CREAT | O_WRONLY, 0644);
	REQUIRE(orphan >= 0 && write(orphan, "exit", 4) == 4 && !unlink("exit"));
}

static void shutdown_with_open_file(void)
{
	char buf[32];
	struct stat parent, st;

	REQUIRE(rmdir("a/b") == -1 && errno == ENOTEMPTY); /* 冷缓存 */
	REQUIRE(!stat("a", &parent) && parent.st_nlink == 3);
	int dir = open("a/b", O_DIRECTORY);
	int fd = openat(dir, "data", O_RDWR);

	REQUIRE(dir >= 0 && fd >= 0 && read(fd, buf, sizeof(buf)) == 4 && !memcmp(buf, "keep", 4));
	REQUIRE(!fchdir(dir) && !unlink("data") && !rmdir("/disk/a/b") && !rmdir("/disk/a"));
	REQUIRE(!getcwd(buf, sizeof(buf)) && errno == ENOENT);
	REQUIRE(openat(dir, "x", O_CREAT | O_RDWR, 0644) == -1 && errno == ENOENT);
	REQUIRE(mkdir("x", 0755) == -1 && errno == ENOENT);
	REQUIRE(!chdir("..") && !stat(".", &st) && st.st_ino == parent.st_ino && !st.st_nlink);
	REQUIRE(!chdir("..") && getcwd(buf, sizeof(buf)) && !strcmp(buf, "/disk"));
	REQUIRE(!close(dir) && !stat(".", &st) && st.st_nlink == 2);
	/* 单独由 cwd 保活。离开时连续释放两层，不能依赖打开的文件。 */
	REQUIRE(!mkdir("new", 0755) && !mkdir("new/sub", 0700) && !chdir("new/sub"));
	REQUIRE(!rmdir("/disk/new/sub") && !rmdir("/disk/new") && !chdir("../.."));
	REQUIRE(getcwd(buf, sizeof(buf)) && !strcmp(buf, "/disk"));
	REQUIRE(!fstat(fd, &st) && !st.st_nlink && write(fd, "!", 1) == 1);
	reboot(RB_POWER_OFF); /* 关机需要收回文件及其仍然引用的两级父目录。 */
	_exit(1);
}

int main(int argc, char **argv)
{
	struct stat root, dir;
	char name[NAME_LEN + 1];
	int fd;

	REQUIRE(argc == 2 && !stat("/", &root) && !chdir("/disk") && !stat(".", &dir));
	REQUIRE(root.st_dev != dir.st_dev && dir.st_ino == 1);
	REQUIRE(open("missing", O_RDONLY) < 0 && errno == ENOENT);
	if (!strcmp(argv[1], "lifecycle")) {
		lifecycle();
		return 0;
	}
	if (!strcmp(argv[1], "shutdown"))
		shutdown_with_open_file();
	if (!strcmp(argv[1], "write")) {
		REQUIRE(!dir.st_size);
		for (int i = 0; i < NFILES; i++) {
			make_name(name, i);
			fd = open(name, O_CREAT | O_EXCL | O_RDWR | O_TRUNC, 0644);
			REQUIRE(fd >= 0);
			if (!i)
				REQUIRE(write(fd, "hello", 5) == 5 && lseek(fd, 2, SEEK_SET) == 2 &&
					write(fd, "LL", 2) == 2);
			REQUIRE(!close(fd));
			if (i == 1 || i == 2)
				write_pair(name, i == 1);
		}
	}
	REQUIRE(!stat("/disk", &dir) && dir.st_size == 3 * 4096);
	enumerate(NFILES);
	for (int i = 0; i < NFILES; i++) {
		make_name(name, i);
		REQUIRE(open(name, O_CREAT | O_EXCL | O_WRONLY, 0644) == -1 && errno == EEXIST);
		verify_file(name, i);
	}
	if (!strcmp(argv[1], "readback")) {
		make_name(name, NFILES);
		fd = open(name, O_CREAT | O_EXCL | O_WRONLY, 0644);
		REQUIRE(fd >= 0 && write(fd, "new", 3) == 3 && !close(fd));
		enumerate(NFILES + 1);
	}
	return 0;
}
