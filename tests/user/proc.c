#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define REQUIRE(expr) do { \
	if (!(expr)) { \
		int tty = open("/dev/console", O_WRONLY); \
		if (tty >= 0) \
			dprintf(tty, "procfs fail line %d errno=%d\n", __LINE__, errno); \
		_exit(__LINE__); \
	} \
} while (0)

#define TEXT_SIZE 128
#define PAGE_BYTES 4096UL
#define TEST_PAGES 32

static size_t read_text(int fd, char *buf, size_t cap)
{
	size_t used = 0;

	for (;;) {
		char part[7];
		ssize_t n = read(fd, part, sizeof(part));

		REQUIRE(n >= 0 && used + (size_t)n < cap);
		if (!n)
			break;
		memcpy(buf + used, part, (size_t)n);
		used += (size_t)n;
	}
	buf[used] = '\0';
	return used;
}

static void read_path(const char *path, char buf[TEXT_SIZE])
{
	int fd = open(path, O_RDONLY);

	REQUIRE(fd >= 0);
	REQUIRE(read_text(fd, buf, TEXT_SIZE) > 0);
	REQUIRE(close(fd) == 0);
}

static unsigned long mem_field(const char *buf, const char *field)
{
	const char *value = strstr(buf, field);
	char *end;

	REQUIRE(value != NULL);
	value += strlen(field);
	unsigned long n = strtoul(value, &end, 10);

	REQUIRE(end != value && !strncmp(end, " kB\n", 4));
	return n;
}

static void test_meminfo(void)
{
	char before[TEXT_SIZE], held[TEXT_SIZE], after[TEXT_SIZE];
	struct stat st;
	int fd = open("/proc/meminfo", O_RDONLY);

	REQUIRE(fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode));
	size_t len = read_text(fd, before, sizeof(before));
	unsigned long total = mem_field(before, "MemTotal: ");
	unsigned long free = mem_field(before, "MemFree: ");

	REQUIRE(total >= free && free > TEST_PAGES * PAGE_BYTES / 1024);
	REQUIRE((off_t)len == st.st_size && lseek(fd, 0, SEEK_END) == st.st_size);
	REQUIRE(lseek(fd, 0, SEEK_SET) == 0 && read(fd, held, 7) == 7);
	volatile unsigned char *pages = mmap(NULL, TEST_PAGES * PAGE_BYTES, PROT_READ | PROT_WRITE,
					     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	REQUIRE(pages != MAP_FAILED);
	for (size_t i = 0; i < TEST_PAGES; i++)
		pages[i * PAGE_BYTES] = (unsigned char)i;

	read_path("/proc/meminfo", after);
	unsigned long free_after = mem_field(after, "MemFree: ");
	REQUIRE(mem_field(after, "MemTotal: ") == total && free_after + 64 <= free);
	REQUIRE(read_text(fd, held + 7, sizeof(held) - 7) + 7 == len && !strcmp(held, before));
	REQUIRE(close(fd) == 0);
	REQUIRE(munmap((void *)pages, TEST_PAGES * PAGE_BYTES) == 0);
	read_path("/proc/meminfo", after);
	REQUIRE(mem_field(after, "MemFree: ") >= free_after + 64);
}

static unsigned long uptime_centiseconds(const char *buf)
{
	char *end;
	unsigned long secs = strtoul(buf, &end, 10);

	REQUIRE(end != buf && *end == '.');
	const char *frac = end + 1;
	unsigned long decimals = strtoul(frac, &end, 10);

	REQUIRE(end == frac + 2 && *end == '\n');
	return secs * 100 + decimals;
}

static void test_uptime(void)
{
	const struct timespec delay = { .tv_nsec = 25000000 };
	char before[TEXT_SIZE], after[TEXT_SIZE];
	int fd = open("/proc/uptime", O_RDONLY);

	REQUIRE(fd >= 0 && read_text(fd, before, sizeof(before)) > 0);
	REQUIRE(nanosleep(&delay, NULL) == 0);
	REQUIRE(lseek(fd, 0, SEEK_SET) == 0 && read_text(fd, after, sizeof(after)) > 0);
	REQUIRE(!strcmp(before, after));
	REQUIRE(close(fd) == 0);
	read_path("/proc/uptime", after);
	REQUIRE(uptime_centiseconds(after) > uptime_centiseconds(before));
}

static int has_entry(const char *path, const char *name, unsigned char type)
{
	DIR *dir = opendir(path);
	struct dirent *ent;
	int found = 0;

	REQUIRE(dir != NULL);
	errno = 0;
	while ((ent = readdir(dir)) != NULL) {
		if (!strcmp(ent->d_name, name)) {
			REQUIRE(ent->d_type == type && !found);
			found = 1;
		}
	}
	REQUIRE(errno == 0 && closedir(dir) == 0);
	return found;
}

static void test_readonly(void)
{
	struct stat st;

	REQUIRE(has_entry("/", "proc", DT_DIR));
	REQUIRE(has_entry("/proc", "meminfo", DT_REG) && has_entry("/proc", "uptime", DT_REG));
	REQUIRE(stat("/proc", &st) == 0 && (st.st_mode & 0777) == 0555);
	REQUIRE(stat("/proc/meminfo", &st) == 0 && (st.st_mode & 0777) == 0444);
	REQUIRE(open("/proc/meminfo", O_WRONLY | O_TRUNC) == -1 && errno == EROFS);
	REQUIRE(open("/proc/new", O_CREAT | O_WRONLY, 0644) == -1 && errno == EROFS);
	REQUIRE(mkdir("/proc/new", 0755) == -1 && errno == EROFS);
	REQUIRE(unlink("/proc/uptime") == -1 && errno == EROFS);
	REQUIRE(rename("/proc/meminfo", "/proc/other") == -1 && errno == EROFS);
	REQUIRE(stat("/proc/00", &st) == -1 && errno == ENOENT);
	REQUIRE(stat("/proc/01", &st) == -1 && errno == ENOENT);
	REQUIRE(stat("/proc/2147483648", &st) == -1 && errno == ENOENT);
}

static void test_kernel_tasks(void)
{
	char stat_buf[TEXT_SIZE], path[40];
	DIR *dir = opendir("/proc");
	struct dirent *ent;
	int saw_idle = 0, saw_kworker = 0, prev_pid = -1;

	REQUIRE(has_entry("/proc", "0", DT_DIR) && has_entry("/proc/0", "stat", DT_REG));
	read_path("/proc/0/stat", stat_buf);
	REQUIRE(!strcmp(stat_buf, "0 (idle) R 0 0\n"));

	REQUIRE(dir != NULL);
	for (;;) {
		char *end;
		long id;

		errno = 0;
		ent = readdir(dir);
		if (!ent)
			break;
		if (ent->d_type != DT_DIR || ent->d_name[0] < '0' || ent->d_name[0] > '9')
			continue;
		id = strtol(ent->d_name, &end, 10);
		REQUIRE(*end == '\0' && id > prev_pid);
		prev_pid = (int)id;
		if (id == 0) {
			saw_idle = 1;
			continue;
		}
		snprintf(path, sizeof(path), "/proc/%ld/stat", id);
		read_path(path, stat_buf);
		char expected[64];
		snprintf(expected, sizeof(expected), "%ld (kworker) D 0 0\n", id);
		if (!strcmp(stat_buf, expected)) {
			pid_t kpid = (pid_t)id;

			saw_kworker = 1;
			REQUIRE(kill(kpid, 0) == -1 && errno == ESRCH);
			REQUIRE(kill(kpid, SIGKILL) == -1 && errno == ESRCH);
			REQUIRE(getpgid(kpid) == -1 && errno == ESRCH);
			REQUIRE(setpgid(kpid, kpid) == -1 && errno == ESRCH);
		}
	}
	REQUIRE(errno == 0 && closedir(dir) == 0);
	REQUIRE(saw_idle && saw_kworker);
}

static char stat_state(const char *buf, pid_t pid)
{
	char prefix[64], tail[48];

	snprintf(prefix, sizeof(prefix), "%d (proc) ", pid);
	size_t len = strlen(prefix);
	REQUIRE(!strncmp(buf, prefix, len));
	snprintf(tail, sizeof(tail), " %d %d\n", getpid(), getpgrp());
	REQUIRE(!strcmp(buf + len + 1, tail));
	return buf[len];
}

static void test_child(int verify_cached_paths)
{
	char name[16], dir[32], path[40], live[TEXT_SIZE], frozen[TEXT_SIZE], exited[TEXT_SIZE], byte;
	int gate[2], lifetime[2], status;

	REQUIRE(pipe(gate) == 0 && pipe(lifetime) == 0);
	pid_t pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		REQUIRE(close(gate[1]) == 0 && close(lifetime[0]) == 0);
		REQUIRE(read(gate[0], &byte, 1) == 1 && byte == 'G');
		_exit(73);
	}
	REQUIRE(close(gate[0]) == 0 && close(lifetime[1]) == 0);
	snprintf(name, sizeof(name), "%d", pid);
	snprintf(dir, sizeof(dir), "/proc/%s", name);
	snprintf(path, sizeof(path), "%s/stat", dir);
	REQUIRE(has_entry("/proc", name, DT_DIR) && has_entry(dir, "stat", DT_REG));
	int dirfd = open(dir, O_RDONLY | O_DIRECTORY);
	REQUIRE(dirfd >= 0);
	int livefd = openat(dirfd, "stat", O_RDONLY);
	REQUIRE(livefd >= 0 && read_text(livefd, live, sizeof(live)) > 0);
	char state = stat_state(live, pid);
	REQUIRE(state == 'R' || state == 'S');
	REQUIRE(lseek(livefd, 0, SEEK_SET) == 0 && read(livefd, frozen, 6) == 6);

	REQUIRE(write(gate[1], "G", 1) == 1 && close(gate[1]) == 0);
	/* 子进程退出关闭最后的写端，父进程从 EOF 唤醒后仍未回收它。 */
	REQUIRE(read(lifetime[0], &byte, 1) == 0 && close(lifetime[0]) == 0);
	int zombiefd = open(path, O_RDONLY);
	REQUIRE(zombiefd >= 0 && read_text(zombiefd, exited, sizeof(exited)) > 0);
	REQUIRE(stat_state(exited, pid) == 'Z' && has_entry("/proc", name, DT_DIR));
	REQUIRE(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 73);

	if (verify_cached_paths) {
		struct stat st;

		REQUIRE(stat(dir, &st) == -1 && errno == ENOENT);
		REQUIRE(open(path, O_RDONLY) == -1 && errno == ENOENT);
		REQUIRE(openat(dirfd, "stat", O_RDONLY) == -1 && errno == ENOENT);
		REQUIRE(openat(dirfd, ".", O_RDONLY | O_DIRECTORY) == -1 && errno == ENOENT);
		REQUIRE(!has_entry("/proc", name, DT_DIR));
	}
	REQUIRE(read_text(livefd, frozen + 6, sizeof(frozen) - 6) > 0 && !strcmp(live, frozen));
	REQUIRE(lseek(zombiefd, 0, SEEK_SET) == 0 && read_text(zombiefd, frozen, sizeof(frozen)) > 0);
	REQUIRE(!strcmp(exited, frozen));
	REQUIRE(close(dirfd) == 0 && close(livefd) == 0 && close(zombiefd) == 0);
}

static void test_maps(void)
{
	char path[40], maps[1024], expected_rw[80], expected_left[80], expected_right[80];
	int fd;

	REQUIRE(has_entry("/proc/0", "maps", DT_REG));
	fd = open("/proc/0/maps", O_RDONLY);
	REQUIRE(fd >= 0 && read_text(fd, maps, sizeof(maps)) == 0 && close(fd) == 0);

	unsigned char *region = mmap(NULL, 3 * PAGE_BYTES, PROT_READ | PROT_WRITE,
				     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	REQUIRE(region != MAP_FAILED);
	snprintf(path, sizeof(path), "/proc/%d/maps", getpid());
	fd = open(path, O_RDONLY);
	REQUIRE(fd >= 0 && read_text(fd, maps, sizeof(maps)) > 0);
	snprintf(expected_rw, sizeof(expected_rw), "%08lx-%08lx rw-p 00000000 00:00 0\n",
		 (unsigned long)region, (unsigned long)(region + 3 * PAGE_BYTES));
	REQUIRE(strstr(maps, expected_rw) != NULL);

	REQUIRE(munmap(region + PAGE_BYTES, PAGE_BYTES) == 0);
	char split_maps[1024];
	int fd2 = open(path, O_RDONLY);
	REQUIRE(fd2 >= 0 && read_text(fd2, split_maps, sizeof(split_maps)) > 0 && close(fd2) == 0);
	snprintf(expected_left, sizeof(expected_left), "%08lx-%08lx rw-p 00000000 00:00 0\n",
		 (unsigned long)region, (unsigned long)(region + PAGE_BYTES));
	snprintf(expected_right, sizeof(expected_right), "%08lx-%08lx rw-p 00000000 00:00 0\n",
		 (unsigned long)(region + 2 * PAGE_BYTES), (unsigned long)(region + 3 * PAGE_BYTES));
	REQUIRE(!strstr(split_maps, expected_rw) &&
		strstr(split_maps, expected_left) && strstr(split_maps, expected_right));

	/* 已打开的快照在后续 munmap 后仍保持打开时的内容。 */
	REQUIRE(munmap(region, 3 * PAGE_BYTES) == 0);
	char replay[1024];
	REQUIRE(lseek(fd, 0, SEEK_SET) == 0 && read_text(fd, replay, sizeof(replay)) > 0);
	REQUIRE(!strcmp(maps, replay) && close(fd) == 0);
}

int main(void)
{
	test_meminfo();
	test_uptime();
	test_readonly();
	test_kernel_tasks();
	test_maps();
	test_child(1);
	/* 回收后不重查 PID 路径，交给内核资源基线检查缓存是否主动摘除。 */
	test_child(0);
	return 0;
}
