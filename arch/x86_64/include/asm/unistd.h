#ifndef _ASM_X86_64_UNISTD_H
#define _ASM_X86_64_UNISTD_H

/* Minux x86-64 系统调用编号，与 Linux x86-64 ABI 保持一致。 */
#define __NR_read           0
#define __NR_write          1
#define __NR_close          3
#define __NR_fstat          5
#define __NR_lseek          8
#define __NR_mmap           9
#define __NR_munmap         11
#define __NR_rt_sigaction   13
#define __NR_rt_sigprocmask 14
#define __NR_ioctl          16
#define __NR_nanosleep      35
#define __NR_getpid         39
#define __NR_socket         41
#define __NR_sendto         44
#define __NR_recvfrom       45
#define __NR_bind           49
#define __NR_clone          56
#define __NR_fork           57
#define __NR_execve         59
#define __NR_exit           60
#define __NR_wait4          61
#define __NR_kill           62
#define __NR_fcntl          72
#define __NR_getcwd         79
#define __NR_chdir          80
#define __NR_fchdir         81
#define __NR_getrusage      98
#define __NR_setpgid        109
#define __NR_getpgid        121
#define __NR_rt_sigpending  127
#define __NR_reboot         169
#define __NR_getdents64     217
#define __NR_clock_gettime  228
#define __NR_openat         257
#define __NR_mkdirat        258
#define __NR_newfstatat     262
#define __NR_unlinkat       263
#define __NR_ppoll          271
#define __NR_dup3           292
#define __NR_pipe2          293
#define __NR_renameat2      316

#endif /* _ASM_X86_64_UNISTD_H */
