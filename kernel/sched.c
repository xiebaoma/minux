#include <minux/bug.h>
#include <minux/errno.h>
#include <minux/irq.h>
#include <minux/mm.h>
#include <minux/paging.h>
#include <minux/signal.h>
#include <minux/switch_to.h>
#include <minux/task.h>
#include <minux/wait.h>
#include "task_internal.h"

struct task_struct boot_task;
static struct task_struct *current_task;
/* 启动任务进入 idle 循环后，仅在没有其他任务可运行时接手。 */
static struct task_struct *idle_task;
/* 本地中断关闭时访问，按 FIFO 排列等待运行的普通任务。 */
static LIST_HEAD(run_queue);
/* 单 hart 上，接手的任务会在再次调度前回收这个已退出的任务。 */
static struct task_struct *dead_task;

void task_init(void)
{
	boot_task.state = TASK_RUNNING;
	init_task_lists(&boot_task);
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

	//切换页表
	if (prev->mm != next->mm)
		arch_pgd_activate(next->mm ? next->mm->pgd : NULL);
	arch_switch_to(&prev->context, next->context);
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
	/* 关中断检查队列，待处理中断可以唤醒 CPU，恢复总开关后再处理。 */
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

int wait_event_interruptible(struct wait_queue *queue, bool (*ready)(void *), void *arg)
{
	unsigned long flags = arch_local_irq_save();
	struct task_struct *task = current_task;
	int err = 0;

	for (;;) {
		if (signal_has_pending(task)) {
			err = -EINTR;
			break;
		}
		if (ready(arg))
			break;
		BUG_ON(!idle_task || task == idle_task);
		task->state = TASK_INTERRUPTIBLE;
		list_add_tail(&task->run_list, &queue->tasks);
		schedule_irq_disabled();
	}
	arch_local_irq_restore(flags);
	return err;
}

void wake_up_all(struct wait_queue *queue)
{
	unsigned long flags = arch_local_irq_save();
	struct task_struct *task, *next;

	list_for_each_entry_safe(task, next, &queue->tasks, run_list) {
		list_del_init(&task->run_list);
		task_enqueue_runnable_locked(task);
	}
	arch_local_irq_restore(flags);
}
