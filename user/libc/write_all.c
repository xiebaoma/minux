#include <errno.h>
#include <unistd.h>

int write_all(int fd, const void *buf, size_t count)
{
	const char *next = buf;
	int saved_errno = errno;

	while (count) {
		ssize_t n = write(fd, next, count);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (!n) {
			errno = EIO;
			return -1;
		}
		next += n;
		count -= n;
	}
	errno = saved_errno;
	return 0;
}
