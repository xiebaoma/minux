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

#define MULTI_INIT_LEN (3 * 4096 + 333)
#define MULTI_APPEND_LEN 700
#define MULTI_TOTAL_LEN (MULTI_INIT_LEN + MULTI_APPEND_LEN)
#define EXT_LEAVES_BLOCKS 12

static unsigned char multi_byte(int pos)
{
	if (pos >= 4090 && pos < 4120)
		return (unsigned char)('A' + (pos - 4090) % 26);
	if (pos >= MULTI_INIT_LEN)
		return (unsigned char)(0x80 + (pos - MULTI_INIT_LEN) % 97);
	return (unsigned char)((pos * 29 + 17) & 0xff);
}

static void fill_ext_block(unsigned char *blk, int idx)
{
	for (int i = 0; i < 4096; i++)
		blk[i] = (unsigned char)((idx * 53 + i * 7 + 3) & 0xff);
}

static void persist_boot1(void)
{
	static unsigned char blk[4096];
	static unsigned char big[MULTI_TOTAL_LEN];
	struct stat st;
	int fd, dir_fd;

	/* 1. 多级目录、空目录、删空后保留目录块的目录，以及将被完整删除的目录树。 */
	REQUIRE(!mkdir("app", 0755) && !mkdir("app/src", 0750) && !mkdir("app/src/core", 0700));
	REQUIRE(!mkdir("app/empty", 0755) && !mkdir("app/cleared", 0755));
	REQUIRE(!mkdir("temp_tree", 0755) && !mkdir("temp_tree/sub", 0755));

	for (int i = 0; i < 3; i++) {
		char path[32];

		snprintf(path, sizeof(path), "app/cleared/tmp%d", i);
		fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
		REQUIRE(fd >= 0 && write(fd, "slot", 4) == 4 && !close(fd));
	}
	for (int i = 0; i < 3; i++) {
		char path[32];

		snprintf(path, sizeof(path), "app/cleared/tmp%d", i);
		REQUIRE(!unlink(path));
	}

	/* 2. 跨多个数据块写入、跨块覆盖与 O_APPEND 追加。 */
	for (int i = 0; i < MULTI_INIT_LEN; i++)
		big[i] = (unsigned char)((i * 29 + 17) & 0xff);
	fd = open("app/src/core/multi.bin", O_CREAT | O_EXCL | O_RDWR, 0644);
	REQUIRE(fd >= 0 && write(fd, big, MULTI_INIT_LEN) == MULTI_INIT_LEN);
	for (int i = 0; i < 30; i++)
		blk[i] = (unsigned char)('A' + i % 26);
	REQUIRE(lseek(fd, 4090, SEEK_SET) == 4090 && write(fd, blk, 30) == 30 && !close(fd));
	fd = open("app/src/core/multi.bin", O_WRONLY | O_APPEND);
	for (int i = 0; i < MULTI_APPEND_LEN; i++)
		big[i] = (unsigned char)(0x80 + i % 97);
	REQUIRE(fd >= 0 && write(fd, big, MULTI_APPEND_LEN) == MULTI_APPEND_LEN && !close(fd));

	/* 3. 先写多块再截断至零。 */
	memset(blk, 'Z', sizeof(blk));
	fd = open("app/zeroed.txt", O_CREAT | O_EXCL | O_WRONLY, 0644);
	REQUIRE(fd >= 0 && write(fd, blk, sizeof(blk)) == sizeof(blk) &&
		write(fd, blk, 904) == 904 && !close(fd));
	fd = open("app/zeroed.txt", O_WRONLY | O_TRUNC);
	REQUIRE(fd >= 0 && !fstat(fd, &st) && st.st_size == 0 && !close(fd));

	/* 4. 稀疏文件（含头部与中间多块逻辑空洞，以及跨块尾写入）。 */
	fd = open("app/sparse.bin", O_CREAT | O_EXCL | O_WRONLY, 0600);
	REQUIRE(fd >= 0);
	REQUIRE(lseek(fd, 4 * 4096 + 17, SEEK_SET) == 4 * 4096 + 17 &&
		write(fd, "SPARSE-MID", 10) == 10);
	REQUIRE(lseek(fd, 20 * 4096 + 4090, SEEK_SET) == 20 * 4096 + 4090 &&
		write(fd, "SPARSE-END", 10) == 10 && !close(fd));

	/* 5. 含外部 Extent 叶子的文件（12 个互不相邻的逻辑块，升级为 depth = 1）。 */
	fd = open("app/extleaf.bin", O_CREAT | O_EXCL | O_WRONLY, 0644);
	REQUIRE(fd >= 0);
	for (int i = 0; i < EXT_LEAVES_BLOCKS; i++) {
		off_t off = (off_t)(i * 2) * 4096;

		fill_ext_block(blk, i);
		REQUIRE(lseek(fd, off, SEEK_SET) == off &&
			write(fd, blk, sizeof(blk)) == sizeof(blk));
	}
	REQUIRE(!close(fd));

	/* 6. 删除部分文件与多级目录，以及运行期打开后删除的延迟回收。 */
	fd = open("temp_tree/sub/dead.txt", O_CREAT | O_EXCL | O_WRONLY, 0644);
	REQUIRE(fd >= 0 && write(fd, blk, sizeof(blk)) == sizeof(blk) && !close(fd));
	fd = open("app/gone.txt", O_CREAT | O_EXCL | O_WRONLY, 0644);
	REQUIRE(fd >= 0 && write(fd, "gone", 4) == 4 && !close(fd));
	REQUIRE(!unlink("temp_tree/sub/dead.txt") && !rmdir("temp_tree/sub") &&
		!rmdir("temp_tree") && !unlink("app/gone.txt"));

	fd = open("app/reclaim_now", O_CREAT | O_EXCL | O_RDWR, 0644);
	REQUIRE(fd >= 0 && write(fd, blk, sizeof(blk)) == sizeof(blk) && !unlink("app/reclaim_now"));
	REQUIRE(!fstat(fd, &st) && st.st_nlink == 0 && lseek(fd, 0, SEEK_SET) == 0 &&
		read(fd, big, 16) == 16 && !memcmp(big, blk, 16) && !close(fd));

	/* 7. 同时持有已 unlink 的多块文件、已删除目录的 fd 和已删除的 cwd 执行正常关机。 */
	int held_file = open("hold_file", O_CREAT | O_EXCL | O_RDWR, 0644);
	REQUIRE(held_file >= 0 && write(held_file, blk, sizeof(blk)) == sizeof(blk) &&
		write(held_file, blk, sizeof(blk)) == sizeof(blk));
	REQUIRE(!mkdir("hold_dir", 0755) && !mkdir("hold_dir/inner", 0700));
	dir_fd = open("hold_dir", O_DIRECTORY);
	REQUIRE(dir_fd >= 0 && !chdir("/disk/hold_dir/inner"));
	REQUIRE(!unlink("/disk/hold_file") && !rmdir("/disk/hold_dir/inner") &&
		!rmdir("/disk/hold_dir"));
	REQUIRE(!fstat(held_file, &st) && st.st_nlink == 0);
	reboot(RB_POWER_OFF);
	_exit(1);
}

static void persist_boot2(void)
{
	static unsigned char blk[4096], expected[4096];
	static unsigned char big[MULTI_TOTAL_LEN];
	struct stat st;
	int fd;

	/* 1. 核对已删除对象全部不可见（包括关机期间延迟回收的无名文件与目录）。 */
	for (const char * const *p = (const char * const[]){
		"temp_tree", "temp_tree/sub", "app/gone.txt", "app/reclaim_now",
		"hold_file", "hold_dir", "hold_dir/inner", "app/cleared/tmp0", NULL
	}; *p; p++)
		REQUIRE(stat(*p, &st) == -1 && errno == ENOENT);

	/* 2. 核对目录结构、权限类型与链接计数。 */
	REQUIRE(!stat("app", &st) && S_ISDIR(st.st_mode) && st.st_nlink == 5);
	REQUIRE(!stat("app/src", &st) && S_ISDIR(st.st_mode) && (st.st_mode & 0777) == 0750 &&
		st.st_nlink == 3);
	REQUIRE(!stat("app/src/core", &st) && S_ISDIR(st.st_mode) &&
		(st.st_mode & 0777) == 0700 && st.st_nlink == 2);
	REQUIRE(!stat("app/empty", &st) && S_ISDIR(st.st_mode) && st.st_size == 0 &&
		st.st_nlink == 2);
	REQUIRE(!stat("app/cleared", &st) && S_ISDIR(st.st_mode) && st.st_size == 4096 &&
		st.st_nlink == 2);

	/* 3. 逐字节核对跨块覆盖+追加文件、截断为零文件、稀疏文件空洞及外部 Extent 叶子文件。 */
	fd = open("app/src/core/multi.bin", O_RDONLY);
	REQUIRE(fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) &&
		st.st_size == MULTI_TOTAL_LEN && st.st_nlink == 1);
	REQUIRE(read(fd, big, sizeof(big)) == MULTI_TOTAL_LEN && read(fd, blk, 1) == 0 &&
		!close(fd));
	for (int i = 0; i < MULTI_TOTAL_LEN; i++)
		REQUIRE(big[i] == multi_byte(i));

	fd = open("app/zeroed.txt", O_RDONLY);
	REQUIRE(fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size == 0 &&
		read(fd, blk, 1) == 0 && !close(fd));

	off_t sparse_size = 20 * 4096 + 4100;
	fd = open("app/sparse.bin", O_RDONLY);
	REQUIRE(fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) &&
		(st.st_mode & 0777) == 0644 && st.st_size == sparse_size);
	for (off_t off = 0; off < sparse_size; off += sizeof(blk)) {
		int want = sparse_size - off < (off_t)sizeof(blk) ?
			   (int)(sparse_size - off) : (int)sizeof(blk);

		memset(expected, 0, sizeof(expected));
		if (off == 4 * 4096)
			memcpy(expected + 17, "SPARSE-MID", 10);
		if (off == 20 * 4096)
			memcpy(expected + 4090, "SPARSE-END", 6);
		if (off == 21 * 4096)
			memcpy(expected, "-END", 4);
		REQUIRE(read(fd, blk, sizeof(blk)) == want && !memcmp(blk, expected, want));
	}
	REQUIRE(!close(fd));

	struct stat ext_st, reused_st;
	off_t ext_size = (off_t)((EXT_LEAVES_BLOCKS - 1) * 2 + 1) * 4096;
	fd = open("app/extleaf.bin", O_RDONLY);
	REQUIRE(fd >= 0 && !fstat(fd, &ext_st) && S_ISREG(ext_st.st_mode) && ext_st.st_size == ext_size);
	for (int b = 0; b <= (EXT_LEAVES_BLOCKS - 1) * 2; b++) {
		if (b % 2 == 0)
			fill_ext_block(expected, b / 2);
		else
			memset(expected, 0, sizeof(expected));
		REQUIRE(read(fd, blk, sizeof(blk)) == sizeof(blk) &&
			!memcmp(blk, expected, sizeof(blk)));
	}
	REQUIRE(read(fd, blk, 1) == 0 && !close(fd));

	/* 4. 在保留空槽的目录与根目录新建文件以验证已回收 inode/数据块复用，修改已有文件并关机。 */
	fd = open("app/cleared/reused1.dat", O_CREAT | O_EXCL | O_WRONLY, 0644);
	memset(blk, 'R', sizeof(blk));
	REQUIRE(fd >= 0 && write(fd, blk, sizeof(blk)) == sizeof(blk) &&
		!fstat(fd, &reused_st) && reused_st.st_ino < ext_st.st_ino && !close(fd));
	REQUIRE(!stat("app/cleared", &st) && st.st_size == 4096); /* 复用了原有空槽，未扩容 */

	fd = open("app/reused2.dat", O_CREAT | O_EXCL | O_WRONLY, 0644);
	REQUIRE(fd >= 0 && write(fd, "reused2\n", 8) == 8 && !close(fd));

	fd = open("app/zeroed.txt", O_WRONLY | O_APPEND);
	REQUIRE(fd >= 0 && write(fd, "boot2-line\n", 11) == 11 && !close(fd));
	REQUIRE(!rmdir("app/empty"));

	reboot(RB_POWER_OFF);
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
	if (!strcmp(argv[1], "persist-boot1"))
		persist_boot1();
	if (!strcmp(argv[1], "persist-boot2"))
		persist_boot2();
	if (!strcmp(argv[1], "sync-poweroff") || !strcmp(argv[1], "sync-reboot")) {
		fd = open("touch", O_CREAT | O_EXCL | O_WRONLY, 0644);
		REQUIRE(fd >= 0 && !close(fd));
		reboot(!strcmp(argv[1], "sync-reboot") ? RB_AUTOBOOT : RB_POWER_OFF);
		_exit(1);
	}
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
