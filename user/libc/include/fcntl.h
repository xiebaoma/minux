#ifndef MINUX_USER_FCNTL_H
#define MINUX_USER_FCNTL_H

#include <minux/fcntl.h>

int open(const char *path, int flags, ...);
int openat(int dirfd, const char *path, int flags, ...);
int fcntl(int fd, int cmd, ...);

#endif
