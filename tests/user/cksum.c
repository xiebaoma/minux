#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static enum {
	WRITE_NORMAL,
	WRITE_SHORT,
	WRITE_INTERRUPTED,
	WRITE_FAILED,
} next_write;

ssize_t __real_write(int fd, const void *buf, size_t count);
int __real_main(int argc, char *argv[]);

ssize_t __wrap_write(int fd, const void *buf, size_t count)
{
	if (fd == STDOUT_FILENO) {
		switch (next_write) {
		case WRITE_SHORT:
			next_write = WRITE_INTERRUPTED;
			if (count > 2)
				count = 2;
			break;
		case WRITE_INTERRUPTED:
			next_write = WRITE_NORMAL;
			errno = EINTR;
			return -1;
		case WRITE_FAILED:
			next_write = WRITE_NORMAL;
			errno = EIO;
			return -1;
		case WRITE_NORMAL:
			break;
		}
	}
	return __real_write(fd, buf, count);
}

int __wrap_main(int argc, char *argv[])
{
	if (argc == 2 && !strcmp(argv[1], "--format")) {
		int written = printf("%" PRIu32 " %zu %s %%\n", UINT32_MAX, SIZE_MAX, "minux");
		return written != (int)(sizeof("4294967295 18446744073709551615 minux %\n") - 1);
	}

	/* 收走注入参数，让上游 main 正常从 stdin 读取。 */
	if (argc == 2 && !strcmp(argv[1], "--short-write"))
		next_write = WRITE_SHORT;
	else if (argc == 2 && !strcmp(argv[1], "--fail-write"))
		next_write = WRITE_FAILED;
	if (next_write != WRITE_NORMAL)
		argv[--argc] = NULL;

	int status = __real_main(argc, argv);
	return next_write == WRITE_NORMAL ? status : 99;
}
