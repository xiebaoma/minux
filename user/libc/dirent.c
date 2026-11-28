#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DIR_BUF_SIZE 1024

struct __dirstream {
	int fd;
	size_t pos;
	size_t len;
	struct dirent entry;
	unsigned char buf[DIR_BUF_SIZE] __attribute__((aligned(8)));
};

DIR *fdopendir(int fd)
{
	int saved_errno = errno;
	DIR *dir;

	if (getdents64(fd, NULL, 0) < 0 && errno != EINVAL)
		return NULL;
	dir = malloc(sizeof(*dir));
	if (!dir)
		return NULL;
	dir->fd = fd;
	dir->pos = 0;
	dir->len = 0;
	errno = saved_errno;
	return dir;
}

DIR *opendir(const char *path)
{
	int saved_errno = errno;
	int fd = open(path, O_RDONLY | O_DIRECTORY);
	DIR *dir;

	if (fd < 0)
		return NULL;
	dir = malloc(sizeof(*dir));
	if (!dir) {
		int err = errno;

		close(fd);
		errno = err;
		return NULL;
	}
	dir->fd = fd;
	dir->pos = 0;
	dir->len = 0;
	errno = saved_errno;
	return dir;
}

struct dirent *readdir(DIR *dir)
{
	const struct minux_dirent64 *k;
	size_t namelen;

	if (!dir) {
		errno = EBADF;
		return NULL;
	}
	if (dir->pos >= dir->len) {
		ssize_t n = getdents64(dir->fd, dir->buf, sizeof(dir->buf));

		if (n <= 0)
			return NULL;
		dir->pos = 0;
		dir->len = (size_t)n;
	}
	k = (const void *)(dir->buf + dir->pos);
	if (!k->d_reclen || k->d_reclen > dir->len - dir->pos) {
		errno = EIO;
		return NULL;
	}
	dir->pos += k->d_reclen;

	dir->entry.d_ino = (ino_t)k->d_ino;
	dir->entry.d_off = (off_t)k->d_off;
	dir->entry.d_reclen = sizeof(dir->entry);
	dir->entry.d_type = k->d_type;
	namelen = strlen(k->d_name);
	if (namelen >= sizeof(dir->entry.d_name))
		namelen = sizeof(dir->entry.d_name) - 1;
	memcpy(dir->entry.d_name, k->d_name, namelen);
	dir->entry.d_name[namelen] = '\0';
	return &dir->entry;
}

int closedir(DIR *dir)
{
	int fd;

	if (!dir) {
		errno = EBADF;
		return -1;
	}
	fd = dir->fd;
	free(dir);
	return close(fd);
}

int dirfd(DIR *dir)
{
	if (!dir) {
		errno = EINVAL;
		return -1;
	}
	return dir->fd;
}
