#ifndef MINUX_USER_POLL_H
#define MINUX_USER_POLL_H

#include <minux/poll.h>
#include <signal.h>
#include <time.h>

typedef unsigned long nfds_t;

int ppoll(struct pollfd *fds, nfds_t nfds, const struct timespec *timeout,
	  const sigset_t *sigmask);

#endif
