#ifndef _MINUX_WAIT_H
#define _MINUX_WAIT_H

#include <minux/list.h>
#include <minux/types.h>

struct wait_queue {
	struct list_head tasks;
	struct list_head entries;
};

struct task_struct;
struct wait_queue_entry {
	struct list_head node;
	struct task_struct *task;
};

#define WAIT_QUEUE_INIT(queue) { \
	.tasks = LIST_HEAD_INIT((queue).tasks), \
	.entries = LIST_HEAD_INIT((queue).entries), \
}

static inline void init_wait_queue(struct wait_queue *queue)
{
	INIT_LIST_HEAD(&queue->tasks);
	INIT_LIST_HEAD(&queue->entries);
}

/*
 * 普通线程在 idle 路径建立后调用。ready 在关中断区间内检查，
 * 不得阻塞。每次唤醒后重新检查条件，返回时保留调用者的中断状态。
 * 睡眠期间队列及条件数据必须保持有效，且调用者不得持有自旋锁。
 */
// 让当前task_struct睡眠，知道指定条件成立
void wait_event(struct wait_queue *queue, bool (*ready)(void *), void *arg);
/*
 * 可中断睡眠：检查条件前先检查未屏蔽且未忽略的待处理信号。
 * 有信号时返回 -EINTR，条件满足时返回 0。
 */
int wait_event_interruptible(struct wait_queue *queue, bool (*ready)(void *), void *arg);

/*
 * deadline 为绝对单调纳秒值，TIMER_NO_DEADLINE 表示无截止时间。
 * 到期返回 -ETIMEDOUT。ready 可为 NULL。queue 为 NULL 时，事件可以通过
 * task_wake_interruptible() 唤醒任务，条件检查和入睡仍在同一关中断区间。
 */
int wait_event_interruptible_until(struct wait_queue *queue, bool (*ready)(void *),
				   void *arg, u64 deadline);

/* 定时器中断唤醒到期任务，并取得下一个截止时间。 */
u64 expire_timed_waits(u64 now);

/* 发布条件后调用，将所有等待者按入队次序移到就绪队列。可在中断中调用。 */
void wake_up_all(struct wait_queue *queue);

#endif /* _MINUX_WAIT_H */
