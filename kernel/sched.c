#include <minux/bug.h>
#include <minux/irq.h>
#ifdef CONFIG_USER_MODE
#include <minux/mm.h>
#include <minux/paging.h>
#endif
#ifdef CONFIG_USER_TASKS
#include <minux/signal.h>
#endif
#ifdef CONFIG_TIMED_WAITS
#include <minux/errno.h>
#include <minux/timer.h>
#endif
#include <minux/string.h>
#include <minux/switch_to.h>
#include <minux/task.h>
#include <minux/wait.h>
#include "task_internal.h"

struct task_struct boot_task;
static struct task_struct *current_task;
/* 启动任务进入 idle 循环后，仅在没有其他任务可运行时接手。 */
static struct task_struct *idle_task;
/* 本地中断关闭时访问，按 FIFO 排列等待运行的普通任务。 */
static struct list_head run_queue;
#ifdef CONFIG_TIMED_WAITS
/* 独立于 run_list，任务可以同时等待 I/O 和定时器。 */
static struct list_head timed_waits;
struct timed_wait {
	struct list_head node;
	struct task_struct *task;
	u64 deadline;
};
#endif

/* 单 hart 上，接手的任务会在再次调度前回收这个已退出的任务。 */
static struct task_struct *dead_task;

void task_init(void)
{
	INIT_LIST_HEAD(&all_tasks);
	INIT_LIST_HEAD(&run_queue);
#ifdef CONFIG_TIMED_WAITS
	INIT_LIST_HEAD(&timed_waits);
#endif
	boot_task.state = TASK_RUNNING;
	memcpy(boot_task.comm, "idle", sizeof("idle"));
	init_task_lists(&boot_task);
	list_add_tail(&boot_task.task_node, &all_tasks);
	current_task = &boot_task;
}

struct task_struct *task_current(void)
{
	return current_task;
}

void finish_task_switch(void)
{
	struct task_struct *task = dead_task;

	if (!task)
		return;
	dead_task = NULL;
	task_reap_dead(task);
}

void task_enqueue_runnable_locked(struct task_struct *task)
{
	task->state = TASK_RUNNABLE;
	list_add_tail(&task->run_list, &run_queue);
}

void task_wake_interruptible_locked(struct task_struct *task)
{
	if (task && task->state == TASK_INTERRUPTIBLE) {
		list_del_init(&task->run_list);
		task_enqueue_runnable_locked(task);
	}
}

void task_wake_interruptible(struct task_struct *task)
{
	unsigned long flags = arch_local_irq_save();

	task_wake_interruptible_locked(task);
	arch_local_irq_restore(flags);
}

void task_switch(struct task_struct *next)
{
	struct task_struct *prev = current_task;

	BUG_ON(!prev || !next);
	if (prev == next)
		return;
	BUG_ON(next->state != TASK_RUNNABLE || !next->context);

	if (next != idle_task)
		list_del_init(&next->run_list);
	if (prev->state == TASK_DEAD) {
		dead_task = prev;
	} else if (prev->state == TASK_RUNNING) {
		prev->state = TASK_RUNNABLE;
		if (prev != idle_task)
			list_add_tail(&prev->run_list, &run_queue);
	}
	next->state = TASK_RUNNING;
	current_task = next;

#ifdef CONFIG_USER_MODE
	if (prev->mm != next->mm)
		arch_pgd_activate(next->mm ? next->mm->pgd : NULL);
#endif
	arch_switch_to(&prev->context, next->context, next->mm ? task_stack_top(next) : NULL);
	finish_task_switch();
}

static void schedule_irq_disabled(void)
{
	if (!list_empty(&run_queue)) {
		task_switch(list_first_entry(&run_queue, struct task_struct, run_list));
	} else if (current_task->state != TASK_RUNNING) {
		BUG_ON(!idle_task);
		task_switch(idle_task);
	}
}

void schedule(void)
{
	unsigned long flags = arch_local_irq_save();

	schedule_irq_disabled();
	arch_local_irq_restore(flags);
}

void task_idle_once(void)
{
	unsigned long flags = arch_local_irq_save();

	BUG_ON(current_task != &boot_task);
	idle_task = &boot_task;
	/* 关中断检查队列，由架构等待入口接收随后到达的中断。 */
	if (list_empty(&run_queue))
		arch_wait_for_interrupt();
	else
		schedule_irq_disabled();
	arch_local_irq_restore(flags);
}

void wait_event(struct wait_queue *queue, bool (*ready)(void *), void *arg)
{
	unsigned long flags = arch_local_irq_save();
	struct task_struct *task = current_task;

	while (!ready(arg)) {
		BUG_ON(!idle_task || task == idle_task);
		task->state = TASK_BLOCKED;
		list_add_tail(&task->run_list, &queue->tasks);
		schedule_irq_disabled();
	}
	arch_local_irq_restore(flags);
}

#ifdef CONFIG_TIMED_WAITS
static u64 next_wait_deadline(void)
{
	if (list_empty(&timed_waits))
		return TIMER_NO_DEADLINE;
	return list_first_entry(&timed_waits, struct timed_wait, node)->deadline;
}

static void add_timed_wait(struct timed_wait *wait)
{
	struct list_head *pos;

	list_for_each(pos, &timed_waits) {
		if (wait->deadline < list_entry(pos, struct timed_wait, node)->deadline)
			break;
	}
	list_add_tail(&wait->node, pos);
	if (timed_waits.next == &wait->node)
		timer_set_wakeup(wait->deadline);
}

u64 expire_timed_waits(u64 now)
{
	while (!list_empty(&timed_waits)) {
		struct timed_wait *wait = list_first_entry(&timed_waits, struct timed_wait, node);

		if (wait->deadline > now)
			return wait->deadline;
		list_del_init(&wait->node);
		task_wake_interruptible_locked(wait->task);
	}
	return TIMER_NO_DEADLINE;
}

int wait_event_interruptible_until(struct wait_queue *queue, bool (*ready)(void *),
				   void *arg, u64 deadline)
{
	unsigned long flags = arch_local_irq_save();
	struct task_struct *task = current_task;
	struct timed_wait wait = { .task = task, .deadline = deadline };
	bool timed = deadline != TIMER_NO_DEADLINE;
	int err = 0;

	INIT_LIST_HEAD(&wait.node);
	for (;;) {
#ifdef CONFIG_USER_TASKS
		if (signal_has_pending(task)) {
			err = -EINTR;
			break;
		}
#endif
		if (ready && ready(arg))
			break;
		if (timed && monotonic_time_ns() >= deadline) {
			err = -ETIMEDOUT;
			break;
		}
		BUG_ON(!idle_task || task == idle_task);
		task->state = TASK_INTERRUPTIBLE;
		if (queue)
			list_add_tail(&task->run_list, &queue->tasks);
		if (timed && list_empty(&wait.node))
			add_timed_wait(&wait);
		schedule_irq_disabled();
	}
	if (!list_empty(&wait.node)) {
		bool first = timed_waits.next == &wait.node;

		list_del_init(&wait.node);
		if (first)
			timer_set_wakeup(next_wait_deadline());
	}
	arch_local_irq_restore(flags);
	return err;
}

int wait_event_interruptible(struct wait_queue *queue, bool (*ready)(void *), void *arg)
{
	return wait_event_interruptible_until(queue, ready, arg, TIMER_NO_DEADLINE);
}
#endif

void wake_up_all(struct wait_queue *queue)
{
	unsigned long flags = arch_local_irq_save();
	struct task_struct *task, *next;
	struct wait_queue_entry *entry;

	list_for_each_entry_safe(task, next, &queue->tasks, run_list) {
		list_del_init(&task->run_list);
		task_enqueue_runnable_locked(task);
	}
	list_for_each_entry(entry, &queue->entries, node)
		task_wake_interruptible_locked(entry->task);
	arch_local_irq_restore(flags);
}
