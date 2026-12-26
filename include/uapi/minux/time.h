#ifndef MINUX_UAPI_TIME_H
#define MINUX_UAPI_TIME_H

#define CLOCK_MONOTONIC 1

#ifndef __ASSEMBLER__
/* 参考 Linux RV64 的 __kernel_timespec 布局。 */
struct minux_timespec {
	long long tv_sec;
	long long tv_nsec;
};

struct minux_timeval {
	long tv_sec;
	long tv_usec;
};
#endif

#endif
