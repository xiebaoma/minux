#ifndef MINUX_UAPI_RESOURCE_H
#define MINUX_UAPI_RESOURCE_H

#define RUSAGE_SELF     0
#define RUSAGE_CHILDREN (-1)
#define RUSAGE_THREAD   1

#ifndef __ASSEMBLER__
#include "time.h"

/* 对应 Linux LP64 的 struct rusage 布局。 */
struct minux_rusage {
	struct minux_timeval ru_utime;
	struct minux_timeval ru_stime;
	long ru_maxrss;
	long ru_ixrss;
	long ru_idrss;
	long ru_isrss;
	long ru_minflt;
	long ru_majflt;
	long ru_nswap;
	long ru_inblock;
	long ru_oublock;
	long ru_msgsnd;
	long ru_msgrcv;
	long ru_nsignals;
	long ru_nvcsw;
	long ru_nivcsw;
};
#endif

#endif
