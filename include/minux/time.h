#ifndef _MINUX_TIME_H
#define _MINUX_TIME_H

#include <uapi/minux/time.h>

/* 被信号打断时写回剩余时间，正常到期返回 0。 */
int nanosleep_interruptible(const struct minux_timespec *req, struct minux_timespec *rem);

#endif
