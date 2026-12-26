#include <asm/trap.h>
#include <asm/unistd.h>
#include <minux/errno.h>
#include <minux/selftest.h>
#include <minux/syscall.h>

static long dispatch_syscall(struct pt_regs *regs)
{
	/* 参考 Linux RV64 从 a7 取 32 位调用号。参数依次位于 a0 至 a5。 */
	switch ((int)regs->x[17]) {
	case __NR_getcwd:
		return sys_getcwd(regs->x[10], regs->x[11]);
	case __NR_dup3:
		return sys_dup3(regs->x[10], regs->x[11], regs->x[12]);
	case __NR_fcntl:
		return sys_fcntl((int)regs->x[10], (unsigned int)regs->x[11],
				 (unsigned int)regs->x[12]);
	case __NR_ioctl:
		return sys_ioctl((int)regs->x[10], (unsigned int)regs->x[11], regs->x[12]);
	case __NR_mkdirat:
		return sys_mkdirat((int)regs->x[10], regs->x[11], (unsigned int)regs->x[12]);
	case __NR_unlinkat:
		return sys_unlinkat((int)regs->x[10], regs->x[11], (int)regs->x[12]);
	case __NR_chdir:
		return sys_chdir(regs->x[10]);
	case __NR_fchdir:
		return sys_fchdir(regs->x[10]);
	case __NR_openat:
		return sys_openat(regs->x[10], regs->x[11], regs->x[12], regs->x[13]);
	case __NR_pipe2:
		return sys_pipe2(regs->x[10], regs->x[11]);
	case __NR_getdents64:
		return sys_getdents64(regs->x[10], regs->x[11], regs->x[12]);
	case __NR_lseek:
		return sys_lseek((int)regs->x[10], (ssize_t)regs->x[11],
				 (unsigned int)regs->x[12]);
	case __NR_read:
		return sys_read(regs->x[10], regs->x[11], regs->x[12]);
	case __NR_write:
		return sys_write(regs->x[10], regs->x[11], regs->x[12]);
	case __NR_ppoll:
		return sys_ppoll(regs->x[10], regs->x[11], regs->x[12],
				 regs->x[13], regs->x[14]);
	case __NR_newfstatat:
		return sys_newfstatat((int)regs->x[10], regs->x[11],
				      regs->x[12], (int)regs->x[13]);
	case __NR_fstat:
		return sys_fstat((int)regs->x[10], regs->x[11]);
	case __NR_close:
		return sys_close(regs->x[10]);
	case __NR_exit:
		sys_exit((int)regs->x[10]);
	case __NR_nanosleep:
		return sys_nanosleep(regs->x[10], regs->x[11]);
	case __NR_clock_gettime:
		return sys_clock_gettime((int)regs->x[10], regs->x[11]);
	case __NR_kill:
		return sys_kill((int)regs->x[10], (int)regs->x[11]);
	case __NR_rt_sigaction:
		return sys_rt_sigaction((int)regs->x[10], regs->x[11],
					regs->x[12], regs->x[13]);
	case __NR_rt_sigprocmask:
		return sys_rt_sigprocmask((int)regs->x[10], regs->x[11],
					  regs->x[12], regs->x[13]);
	case __NR_rt_sigpending:
		return sys_rt_sigpending(regs->x[10], regs->x[11]);
	case __NR_reboot:
		return sys_reboot((int)regs->x[10], (int)regs->x[11],
				  (unsigned int)regs->x[12], regs->x[13]);
	case __NR_setpgid:
		return sys_setpgid((int)regs->x[10], (int)regs->x[11]);
	case __NR_getpgid:
		return sys_getpgid((int)regs->x[10]);
	case __NR_getrusage:
		return sys_getrusage((int)regs->x[10], regs->x[11]);
	case __NR_getpid:
		return sys_getpid();
	case __NR_socket:
		return sys_socket((int)regs->x[10], (int)regs->x[11], (int)regs->x[12]);
	case __NR_bind:
		return sys_bind((int)regs->x[10], regs->x[11], (unsigned int)regs->x[12]);
	case __NR_sendto:
		return sys_sendto((int)regs->x[10], regs->x[11], regs->x[12],
				  (unsigned int)regs->x[13], regs->x[14], (unsigned int)regs->x[15]);
	case __NR_recvfrom:
		return sys_recvfrom((int)regs->x[10], regs->x[11], regs->x[12],
				    (unsigned int)regs->x[13], regs->x[14], regs->x[15]);
	case __NR_munmap:
		return sys_munmap(regs->x[10], regs->x[11]);
	case __NR_clone:
		return sys_clone(regs->x[10], regs->x[11], regs);
	case __NR_execve:
		return sys_execve(regs->x[10], regs->x[11], regs->x[12], regs);
	case __NR_mmap:
		return sys_mmap(regs->x[10], regs->x[11], (int)regs->x[12],
				(int)regs->x[13], (int)regs->x[14], regs->x[15]);
	case __NR_wait4:
		return sys_wait4((int)regs->x[10], regs->x[11],
				 (int)regs->x[12], regs->x[13]);
	case __NR_renameat2:
		return sys_renameat2((int)regs->x[10], regs->x[11],
				     (int)regs->x[12], regs->x[13],
				     (unsigned int)regs->x[14]);
#ifdef CONFIG_SELFTEST
	case __NR_test_copy:
		return selftest_user_copy(regs->x[10], regs->x[11], regs->x[12]);
	case __NR_test_wait:
		return selftest_user_wait(regs->x[10]);
#endif
	default:
		return -ENOSYS;
	}
}

void riscv_handle_syscall(struct pt_regs *regs)
{
	regs->epc += 4; /* ecall 是一条 32 位指令。 */
	regs->x[10] = dispatch_syscall(regs);
}
