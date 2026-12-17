#ifndef MINUX_USER_SIGNAL_H
#define MINUX_USER_SIGNAL_H

#include <errno.h>
#include <minux/signal.h>
#include <sys/types.h>

typedef minux_sigset_t sigset_t;
typedef minux_sighandler_t sighandler_t;

struct sigaction {
	sighandler_t sa_handler;
	unsigned long sa_flags;
#ifdef __x86_64__
	void (*sa_restorer)(void);
#endif
	sigset_t sa_mask;
};

int kill(pid_t pid, int sig);
int sigaction(int sig, const struct sigaction *act, struct sigaction *oldact);
sighandler_t signal(int sig, sighandler_t handler);
int sigprocmask(int how, const sigset_t *set, sigset_t *oldset);
int sigpending(sigset_t *set);

static inline int sigemptyset(sigset_t *set)
{
	if (!set) {
		errno = EINVAL;
		return -1;
	}
	*set = 0;
	return 0;
}

//把 set 初始化为包含所有信号的集合。
static inline int sigfillset(sigset_t *set)
{
	if (!set) {
		errno = EINVAL;
		return -1;
	}
	*set = ~(sigset_t)0;
	return 0;
}

static inline int sigaddset(sigset_t *set, int sig)
{
	if (!set || sig < 1 || sig > _NSIG) {
		errno = EINVAL;
		return -1;
	}
	*set |= (sigset_t)1UL << (sig - 1);
	return 0;
}

static inline int sigdelset(sigset_t *set, int sig)
{
	if (!set || sig < 1 || sig > _NSIG) {
		errno = EINVAL;
		return -1;
	}
	*set &= ~((sigset_t)1UL << (sig - 1));
	return 0;
}

static inline int sigismember(const sigset_t *set, int sig)
{
	if (!set || sig < 1 || sig > _NSIG) {
		errno = EINVAL;
		return -1;
	}
	return (*set & ((sigset_t)1UL << (sig - 1))) != 0;
}

#endif
