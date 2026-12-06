#ifndef _MINUX_POLL_H
#define _MINUX_POLL_H

#include <uapi/minux/poll.h>

struct poll_table;
struct wait_queue;

/* 在关本地中断时登记等待队列。table 为 NULL 时只检查就绪状态。 */
void poll_wait(struct poll_table *table, struct wait_queue *queue);

#endif
