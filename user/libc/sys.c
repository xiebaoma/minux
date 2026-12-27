#include <asm/unistd.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <minux/signal.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <stddef.h>
#include <time.h>
#include <unistd.h>
#include "syscall_internal.h"

_Static_assert(sizeof(struct stat) == sizeof(struct minux_stat), "stat size");
_Static_assert(offsetof(struct stat, st_mode) == offsetof(struct minux_stat, st_mode) &&
	       offsetof(struct stat, st_nlink) == offsetof(struct minux_stat, st_nlink) &&
	       offsetof(struct stat, st_blksize) == offsetof(struct minux_stat, st_blksize),
	       "stat mode, nlink and blksize offsets");
_Static_assert(offsetof(struct stat, st_size) == offsetof(struct minux_stat, st_size),
	       "stat st_size offset");
_Static_assert(offsetof(struct stat, st_blocks) == offsetof(struct minux_stat, st_blocks),
	       "stat st_blocks offset");
_Static_assert(offsetof(struct stat, st_atim) == 72, "stat st_atim offset");
_Static_assert(sizeof(struct timespec) == sizeof(struct minux_timespec), "timespec size");
_Static_assert(offsetof(struct timespec, tv_nsec) == offsetof(struct minux_timespec, tv_nsec),
	       "timespec tv_nsec offset");
_Static_assert(sizeof(struct timeval) == sizeof(struct minux_timeval), "timeval size");
_Static_assert(offsetof(struct timeval, tv_usec) == offsetof(struct minux_timeval, tv_usec),
	       "timeval tv_usec offset");
_Static_assert(sizeof(struct rusage) == sizeof(struct minux_rusage) &&
	       offsetof(struct rusage, ru_mm_dup) == LINUX_RUSAGE_SIZE &&
	       sizeof(struct rusage) == 240, "rusage ABI size");
_Static_assert(offsetof(struct rusage, ru_minflt) == offsetof(struct minux_rusage, ru_minflt) &&
	       offsetof(struct rusage, ru_majflt) == offsetof(struct minux_rusage, ru_majflt) &&
	       offsetof(struct rusage, ru_nvcsw) == offsetof(struct minux_rusage, ru_nvcsw) &&
	       offsetof(struct rusage, ru_nivcsw) == offsetof(struct minux_rusage, ru_nivcsw),
	       "rusage ABI offsets");
_Static_assert(sizeof(struct sockaddr_in) == sizeof(struct minux_sockaddr_in) &&
	       offsetof(struct sockaddr_in, sin_port) == offsetof(struct minux_sockaddr_in, port) &&
	       offsetof(struct sockaddr_in, sin_addr) == offsetof(struct minux_sockaddr_in, addr),
	       "sockaddr_in ABI layout");
_Static_assert(sizeof(socklen_t) == 4, "socklen_t ABI size");

int socket(int domain, int type, int protocol)
{
	return __syscall_ret(__syscall3(__NR_socket, domain, type, protocol));
}

int bind(int fd, const struct sockaddr *addr, socklen_t addrlen)
{
	return __syscall_ret(__syscall3(__NR_bind, fd, (long)addr, addrlen));
}

ssize_t sendto(int fd, const void *buf, size_t len, int flags,
	       const struct sockaddr *dest, socklen_t addrlen)
{
	return __syscall_ret(__syscall6(__NR_sendto, fd, (long)buf, len, flags, (long)dest, addrlen));
}

ssize_t recvfrom(int fd, void *buf, size_t len, int flags,
		 struct sockaddr *src, socklen_t *addrlen)
{
	return __syscall_ret(__syscall6(__NR_recvfrom, fd, (long)buf, len, flags, (long)src, (long)addrlen));
}

int clock_gettime(clockid_t clockid, struct timespec *time)
{
	return __syscall_ret(__syscall2(__NR_clock_gettime, clockid, (long)time));
}

int nanosleep(const struct timespec *req, struct timespec *rem)
{
	return __syscall_ret(__syscall2(__NR_nanosleep, (long)req, (long)rem));
}

int ppoll(struct pollfd *fds, nfds_t nfds, const struct timespec *timeout,
	  const sigset_t *sigmask)
{
	struct timespec copy;
	struct timespec *arg = NULL;

	if (timeout) {
		copy = *timeout;
		arg = &copy;
	}
	return __syscall_ret(__syscall5(__NR_ppoll, (long)fds, nfds, (long)arg,
					(long)sigmask, sizeof(sigset_t)));
}

int openat(int dirfd, const char *path, int flags, ...)
{
	unsigned int mode = 0;

	if (flags & O_CREAT) {
		__builtin_va_list ap;

		__builtin_va_start(ap, flags);
		mode = __builtin_va_arg(ap, unsigned int);
		__builtin_va_end(ap);
	}
	return __syscall_ret(__syscall4(__NR_openat, dirfd, (long)path, flags, mode));
}

int open(const char *path, int flags, ...)
{
	unsigned int mode = 0;

	if (flags & O_CREAT) {
		__builtin_va_list ap;

		__builtin_va_start(ap, flags);
		mode = __builtin_va_arg(ap, unsigned int);
		__builtin_va_end(ap);
	}
	return openat(AT_FDCWD, path, flags, mode);
}

int fcntl(int fd, int cmd, ...)
{
	int arg = 0;

	if (cmd == F_SETFL) {
		__builtin_va_list ap;

		__builtin_va_start(ap, cmd);
		arg = __builtin_va_arg(ap, int);
		__builtin_va_end(ap);
	}
	return __syscall_ret(__syscall3(__NR_fcntl, fd, cmd, arg));
}

off_t lseek(int fd, off_t offset, int whence)
{
	return __syscall_ret(__syscall3(__NR_lseek, fd, offset, (unsigned int)whence));
}

ssize_t read(int fd, void *buf, size_t count)
{
	return __syscall_ret(__syscall3(__NR_read, fd, (long)buf, count));
}

ssize_t write(int fd, const void *buf, size_t count)
{
	return __syscall_ret(__syscall3(__NR_write, fd, (long)buf, count));
}

int close(int fd)
{
	return __syscall_ret(__syscall1(__NR_close, fd));
}

int dup2(int oldfd, int newfd)
{
	if (oldfd == newfd) {
		struct stat st;

		return fstat(oldfd, &st) < 0 ? -1 : newfd;
	}
	return dup3(oldfd, newfd, 0);
}

int dup3(int oldfd, int newfd, int flags)
{
	return __syscall_ret(__syscall3(__NR_dup3, oldfd, newfd, flags));
}

int access(const char *path, int mode)
{
	struct stat st;

	if (mode & ~(F_OK | R_OK | W_OK | X_OK)) {
		errno = EINVAL;
		return -1;
	}
	return stat(path, &st);
}

int ioctl(int fd, unsigned long request, ...)
{
	__builtin_va_list ap;
	unsigned long arg;

	__builtin_va_start(ap, request);
	arg = __builtin_va_arg(ap, unsigned long);
	__builtin_va_end(ap);
	return __syscall_ret(__syscall3(__NR_ioctl, fd, request, arg));
}

int pipe(int fds[2])
{
	return pipe2(fds, 0);
}

int pipe2(int fds[2], int flags)
{
	return __syscall_ret(__syscall2(__NR_pipe2, (long)fds, flags));
}

int chdir(const char *path)
{
	return __syscall_ret(__syscall1(__NR_chdir, (long)path));
}

int fchdir(int fd)
{
	return __syscall_ret(__syscall1(__NR_fchdir, fd));
}

char *getcwd(char *buf, size_t size)
{
	if (__syscall_ret(__syscall2(__NR_getcwd, (long)buf, size)) < 0)
		return NULL;
	return buf;
}

ssize_t getdents64(int fd, void *buf, size_t count)
{
	return __syscall_ret(__syscall3(__NR_getdents64, fd, (long)buf, count));
}

int fstat(int fd, struct stat *st)
{
	return __syscall_ret(__syscall2(__NR_fstat, fd, (long)st));
}

int fstatat(int dirfd, const char *path, struct stat *st, int flags)
{
	return __syscall_ret(__syscall4(__NR_newfstatat, dirfd, (long)path, (long)st, flags));
}

int stat(const char *path, struct stat *st)
{
	return fstatat(AT_FDCWD, path, st, 0);
}

int lstat(const char *path, struct stat *st)
{
	return fstatat(AT_FDCWD, path, st, AT_SYMLINK_NOFOLLOW);
}

int mkdirat(int dirfd, const char *path, mode_t mode)
{
	return __syscall_ret(__syscall3(__NR_mkdirat, dirfd, (long)path, mode));
}

int mkdir(const char *path, mode_t mode)
{
	return mkdirat(AT_FDCWD, path, mode);
}

static mode_t process_umask = 0022;

mode_t umask(mode_t mask)
{
	mode_t prev = process_umask;

	process_umask = mask & 0777U;
	return prev;
}

int fchmodat(int dirfd, const char *path, mode_t mode, int flags)
{
	struct stat st;

	(void)mode;
	return fstatat(dirfd, path, &st, flags);
}

int chmod(const char *path, mode_t mode)
{
	return fchmodat(AT_FDCWD, path, mode, 0);
}

int fchmod(int fd, mode_t mode)
{
	struct stat st;

	(void)mode;
	return fstat(fd, &st);
}

int unlinkat(int dirfd, const char *path, int flags)
{
	return __syscall_ret(__syscall3(__NR_unlinkat, dirfd, (long)path, flags));
}

int unlink(const char *path)
{
	return unlinkat(AT_FDCWD, path, 0);
}

int rmdir(const char *path)
{
	return unlinkat(AT_FDCWD, path, AT_REMOVEDIR);
}

int renameat2(int olddirfd, const char *oldpath, int newdirfd, const char *newpath,
	      unsigned int flags)
{
	return __syscall_ret(__syscall5(__NR_renameat2, olddirfd, (long)oldpath,
					newdirfd, (long)newpath, flags));
}

int renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath)
{
	return renameat2(olddirfd, oldpath, newdirfd, newpath, 0);
}

int rename(const char *oldpath, const char *newpath)
{
	return renameat2(AT_FDCWD, oldpath, AT_FDCWD, newpath, 0);
}

int remove(const char *path)
{
	int saved = errno;

	if (unlink(path) == 0)
		return 0;
	if (errno != EISDIR)
		return -1;
	errno = saved;
	return rmdir(path);
}

pid_t fork(void)
{
	return __syscall_ret(__syscall5(__NR_clone, SIGCHLD, 0, 0, 0, 0));
}

pid_t getpid(void)
{
	return __syscall0(__NR_getpid);
}

uid_t getuid(void)
{
	return 0;
}

uid_t geteuid(void)
{
	return 0;
}

gid_t getgid(void)
{
	return 0;
}

gid_t getegid(void)
{
	return 0;
}

int setpgid(pid_t pid, pid_t pgid)
{
	return __syscall_ret(__syscall2(__NR_setpgid, pid, pgid));
}

pid_t getpgid(pid_t pid)
{
	return __syscall_ret(__syscall1(__NR_getpgid, pid));
}

pid_t getpgrp(void)
{
	return getpgid(0);
}

pid_t tcgetpgrp(int fd)
{
	pid_t pgrp = 0;

	if (ioctl(fd, TIOCGPGRP, &pgrp) < 0)
		return -1;
	return pgrp;
}

int tcsetpgrp(int fd, pid_t pgrp)
{
	return ioctl(fd, TIOCSPGRP, &pgrp);
}

int isatty(int fd)
{
	pid_t pgrp;

	return ioctl(fd, TIOCGPGRP, &pgrp) == 0;
}

int execve(const char *path, char *const argv[], char *const envp[])
{
	return __syscall_ret(__syscall3(__NR_execve, (long)path, (long)argv, (long)envp));
}

int getrusage(int who, struct rusage *usage)
{
	if (who != RUSAGE_SELF && who != RUSAGE_THREAD && who != RUSAGE_CHILDREN) {
		errno = EINVAL;
		return -1;
	}
	return __syscall_ret(__syscall2(__NR_getrusage, MINUX_RUSAGE_BASE + who, (long)usage));
}

pid_t wait4(pid_t pid, int *status, int options, struct rusage *rusage)
{
	if (rusage)
		options |= MINUX_WAIT_RUSAGE;
	return __syscall_ret(__syscall4(__NR_wait4, pid, (long)status, options, (long)rusage));
}

pid_t waitpid(pid_t pid, int *status, int options)
{
	return wait4(pid, status, options, NULL);
}

pid_t wait(int *status)
{
	return wait4(-1, status, 0, NULL);
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t offset)
{
	return (void *)__syscall_ret(__syscall6(__NR_mmap, (long)addr, len, prot,
						flags, fd, offset));
}

int munmap(void *addr, size_t len)
{
	return __syscall_ret(__syscall2(__NR_munmap, (long)addr, len));
}

int reboot(int cmd)
{
	return __syscall_ret(__syscall4(__NR_reboot, (long)LINUX_REBOOT_MAGIC1,
					(long)LINUX_REBOOT_MAGIC2, (unsigned int)cmd, 0));
}
