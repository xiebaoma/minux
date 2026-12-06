#ifndef MINUX_USER_TIME_H
#define MINUX_USER_TIME_H

#include <minux/time.h>
#include <sys/types.h>

typedef int clockid_t;

struct timespec {
	time_t tv_sec;
	long tv_nsec;
};

int clock_gettime(clockid_t clockid, struct timespec *time);
int nanosleep(const struct timespec *req, struct timespec *rem);

#endif
