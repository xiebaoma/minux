#ifndef MINUX_USER_SYS_IOCTL_H
#define MINUX_USER_SYS_IOCTL_H

#include <minux/ioctl.h>

int ioctl(int fd, unsigned long request, ...);

#endif
