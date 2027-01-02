#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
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

int main(int argc, char **argv)
{
	struct stat root, dir;
	char name[NAME_LEN + 1];
	int fd;

	REQUIRE(argc == 2 && !stat("/", &root) && !chdir("/disk") && !stat(".", &dir));
	REQUIRE(root.st_dev != dir.st_dev && dir.st_ino == 1);
	REQUIRE(open("missing", O_RDONLY) < 0 && errno == ENOENT);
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
