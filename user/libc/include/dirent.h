#ifndef MINUX_USER_DIRENT_H
#define MINUX_USER_DIRENT_H

#include <minux/dirent.h>
#include <stddef.h>
#include <sys/types.h>

typedef struct __dirstream DIR;

struct dirent {
	ino_t d_ino;
	off_t d_off;
	unsigned short d_reclen;
	unsigned char d_type;
	char d_name[256];
};

ssize_t getdents64(int fd, void *buf, size_t count);
DIR *opendir(const char *path);
DIR *fdopendir(int fd);
struct dirent *readdir(DIR *dir);
int closedir(DIR *dir);
int dirfd(DIR *dir);

#endif
