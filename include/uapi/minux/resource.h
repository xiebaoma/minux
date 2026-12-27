#ifndef MINUX_UAPI_RESOURCE_H
#define MINUX_UAPI_RESOURCE_H

#define RUSAGE_SELF     0
#define RUSAGE_CHILDREN (-1)
#define RUSAGE_THREAD   1

/* Linux 的 who 值和 wait4 选项只请求 144 字节前缀。
 * Minux libc 使用以下显式扩展值，避免越过旧程序的缓冲区。 */
#define MINUX_RUSAGE_BASE 0x10000
#define MINUX_WAIT_RUSAGE 0x10000
#define LINUX_RUSAGE_SIZE 144

#ifndef __ASSEMBLER__
#include "time.h"

struct minux_mm_usage {
	unsigned long elapsed_ns;
	unsigned long leaf_slots;      /* 扫描的末级槽位，含空槽和重复访问。 */
	unsigned long present_visits;  /* 有效叶项访问次数。 */
	unsigned long tables;          /* 分配或释放的页表页数，含根。 */
	unsigned long refs;            /* 数据页增引用或减引用的次数。 */
	unsigned long writable;        /* 写保护前可写的父叶项数。 */
};

/* 前 144 字节遵循 Linux LP64 布局，末尾追加 Minux 统计。 */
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
	struct minux_mm_usage ru_mm_dup;
	struct minux_mm_usage ru_mm_destroy;
};
#endif

#endif
