#include <asm/unistd.h>
#include <errno.h>
#include <signal.h>
#include <stddef.h>
#include "syscall_internal.h"

_Static_assert(sizeof(struct sigaction) == sizeof(struct minux_sigaction) &&
	       offsetof(struct sigaction, sa_handler) ==
		       offsetof(struct minux_sigaction, sa_handler) &&
	       offsetof(struct sigaction, sa_flags) ==
		       offsetof(struct minux_sigaction, sa_flags) &&
	       offsetof(struct sigaction, sa_mask) ==
		       offsetof(struct minux_sigaction, sa_mask),
	       "libc sigaction must match kernel UAPI layout");

int kill(pid_t pid, int sig)
{
	return __syscall_ret(__syscall2(__NR_kill, pid, sig));
}

int sigaction(int sig, const struct sigaction *act, struct sigaction *oldact)
{
	return __syscall_ret(__syscall4(__NR_rt_sigaction, sig, (long)act,
					(long)oldact, sizeof(sigset_t)));
}

//设置进程收到信号 sig 时的处理方式
sighandler_t signal(int sig, sighandler_t handler)
{
	struct sigaction act = { .sa_handler = handler };
	struct sigaction oldact;

	if (handler == SIG_ERR) {
		errno = EINVAL;
		return SIG_ERR;
	}
	if (sigaction(sig, &act, &oldact) < 0)
		return SIG_ERR;
	return oldact.sa_handler;
}

int sigprocmask(int how, const sigset_t *set, sigset_t *oldset)
{
	return __syscall_ret(__syscall4(__NR_rt_sigprocmask, how, (long)set,
					(long)oldset, sizeof(sigset_t)));
}

int sigpending(sigset_t *set)
{
	return __syscall_ret(__syscall2(__NR_rt_sigpending, (long)set, sizeof(*set)));
}
