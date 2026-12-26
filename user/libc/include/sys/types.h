#ifndef MINUX_USER_SYS_TYPES_H
#define MINUX_USER_SYS_TYPES_H

typedef int pid_t;
typedef __PTRDIFF_TYPE__ ssize_t;
typedef long off_t;
typedef unsigned long dev_t;
typedef unsigned long ino_t;
typedef unsigned int mode_t;
#ifdef __x86_64__
typedef unsigned long nlink_t;
#else
typedef unsigned int nlink_t;
#endif
typedef unsigned int uid_t;
typedef unsigned int gid_t;
typedef long blksize_t;
typedef long blkcnt_t;
typedef long time_t;
typedef long suseconds_t;

#endif
