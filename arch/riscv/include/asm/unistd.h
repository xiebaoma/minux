#ifndef _ASM_RISCV_UNISTD_H
#define _ASM_RISCV_UNISTD_H

/* Minux RV64 系统调用编号。和 Linux 保持一致 */
#define __NR_getcwd         17
#define __NR_dup3           24
#define __NR_fcntl          25
#define __NR_ioctl          29
#define __NR_mkdirat        34
#define __NR_unlinkat       35
#define __NR_chdir          49
#define __NR_fchdir         50
#define __NR_openat         56
#define __NR_close          57
#define __NR_pipe2          59
#define __NR_getdents64     61
#define __NR_lseek          62
#define __NR_read           63
#define __NR_write          64
#define __NR_ppoll          73
#define __NR_newfstatat     79
#define __NR_fstat          80
#define __NR_exit           93
#define __NR_nanosleep      101
#define __NR_clock_gettime  113
#define __NR_kill           129
#define __NR_rt_sigaction   134
#define __NR_rt_sigprocmask 135
#define __NR_rt_sigpending  136
#define __NR_reboot         142
#define __NR_setpgid        154
#define __NR_getpgid        155
#define __NR_getrusage      165
#define __NR_getpid         172
#define __NR_socket         198
#define __NR_bind           200
#define __NR_sendto         206
#define __NR_recvfrom       207
#define __NR_munmap         215
#define __NR_clone          220
#define __NR_execve         221
#define __NR_mmap           222
#define __NR_wait4          260
#define __NR_renameat2      276

#ifdef CONFIG_SELFTEST
#define __NR_test_copy (-2)
#define __NR_test_wait (-3)
#endif

#endif /* _ASM_RISCV_UNISTD_H */
