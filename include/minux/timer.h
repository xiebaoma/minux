#ifndef _MINUX_TIMER_H
#define _MINUX_TIMER_H

#include <minux/limits.h>
#include <minux/types.h>

#define TIMER_HZ 10U
#define NSEC_PER_SEC 1000000000ULL
#define TIMER_NO_DEADLINE ULLONG_MAX

unsigned long timer_ticks(void);
u64 monotonic_time_ns(void);

/* 本地中断关闭时更新最早的等待截止时间，同时保留调度 tick。 */
void timer_set_wakeup(u64 deadline);

#endif
