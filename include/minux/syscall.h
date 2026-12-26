#ifndef _MINUX_SYSCALL_H
#define _MINUX_SYSCALL_H

#include <uapi/minux/wait.h>

#ifndef __ASSEMBLER__
#include <minux/compiler.h>
#include <minux/types.h>

struct pt_regs;

long sys_getcwd(uintptr_t buf, size_t size);
long sys_dup3(int oldfd, int newfd, int flags);
long sys_fcntl(int fd, unsigned int cmd, unsigned int arg);
long sys_ioctl(int fd, unsigned int cmd, uintptr_t arg);
long sys_mkdirat(int dirfd, uintptr_t pathname, unsigned int mode);
long sys_unlinkat(int dirfd, uintptr_t pathname, int flags);
long sys_chdir(uintptr_t pathname);
long sys_fchdir(int fd);
long sys_openat(int dirfd, uintptr_t pathname, int flags, unsigned int mode);
long sys_pipe2(uintptr_t pipefd, int flags);
long sys_getdents64(int fd, uintptr_t dirent, size_t count);
long sys_lseek(int fd, ssize_t offset, unsigned int whence);
long sys_read(int fd, uintptr_t buf, size_t count);
long sys_write(int fd, uintptr_t buf, size_t count);
long sys_ppoll(uintptr_t fds, size_t nfds, uintptr_t timeout,
	       uintptr_t sigmask, size_t sigsetsize);
long sys_newfstatat(int dirfd, uintptr_t pathname, uintptr_t statbuf, int flags);
long sys_fstat(int fd, uintptr_t statbuf);
long sys_close(int fd);
long sys_socket(int domain, int type, int protocol);
long sys_bind(int fd, uintptr_t addr, unsigned int addrlen);
long sys_sendto(int fd, uintptr_t buf, size_t len, unsigned int flags,
		uintptr_t dest, unsigned int addrlen);
long sys_recvfrom(int fd, uintptr_t buf, size_t len, unsigned int flags,
		  uintptr_t src, uintptr_t addrlen);
long sys_renameat2(int olddirfd, uintptr_t oldpath, int newdirfd, uintptr_t newpath,
		   unsigned int flags);
long sys_clone(unsigned long flags, uintptr_t stack, const struct pt_regs *regs);
long sys_execve(uintptr_t filename, uintptr_t argv, uintptr_t envp, struct pt_regs *regs);
long sys_mmap(uintptr_t addr, size_t len, int prot, int flags, int fd, long offset);
long sys_munmap(uintptr_t addr, size_t len);
long sys_nanosleep(uintptr_t request, uintptr_t remaining);
long sys_clock_gettime(int clockid, uintptr_t result);
long sys_kill(int pid, int sig);
long sys_rt_sigaction(int sig, uintptr_t act, uintptr_t oldact, size_t sigsetsize);
long sys_rt_sigprocmask(int how, uintptr_t set, uintptr_t oldset, size_t sigsetsize);
long sys_rt_sigpending(uintptr_t set, size_t sigsetsize);
long sys_setpgid(int pid, int pgid);
long sys_getpgid(int pid);
long sys_getrusage(int who, uintptr_t ru);
long sys_getpid(void);
long sys_reboot(int magic1, int magic2, unsigned int cmd, uintptr_t arg);
void sys_exit(int code) __noreturn;
long sys_wait4(int pid, uintptr_t status_addr, int options, uintptr_t rusage_addr);
#endif

#endif /* _MINUX_SYSCALL_H */
