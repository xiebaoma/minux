#ifndef MINUX_UAPI_SIGNAL_H
#define MINUX_UAPI_SIGNAL_H

#define SIGHUP   1
#define SIGINT   2
#define SIGQUIT  3
#define SIGILL   4
#define SIGTRAP  5
#define SIGABRT  6
#define SIGBUS   7
#define SIGFPE   8
#define SIGKILL  9
#define SIGSEGV 11
#define SIGPIPE 13
#define SIGALRM 14
#define SIGTERM 15
#define SIGCHLD 17
#define SIGSTOP 19

#define _NSIG   64

#define SIG_BLOCK   0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

#ifndef __ASSEMBLER__
typedef unsigned long minux_sigset_t;
typedef void (*minux_sighandler_t)(int);

#define SIG_DFL ((minux_sighandler_t)0)
#define SIG_IGN ((minux_sighandler_t)1)
#define SIG_ERR ((minux_sighandler_t)-1)

struct minux_sigaction {
	minux_sighandler_t sa_handler;
	unsigned long sa_flags;
#ifdef __x86_64__
	void (*sa_restorer)(void);
#endif
	minux_sigset_t sa_mask;
};
#endif

#endif
