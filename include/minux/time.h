#ifndef _MINUX_TIME_H
#define _MINUX_TIME_H

#include <minux/types.h>
#include <uapi/minux/time.h>

/* 将相对时长转为绝对单调截止时间，零时长返回截止时间 0。 */
int time_make_deadline(const struct minux_timespec *req, u64 *start, u64 *deadline);
struct minux_timespec time_remaining(const struct minux_timespec *req, u64 start);

/* 被信号打断时写回剩余时间，正常到期返回 0。 */
int nanosleep_interruptible(const struct minux_timespec *req, struct minux_timespec *rem);

#endif
