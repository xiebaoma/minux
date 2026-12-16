#ifndef _MINUX_KERNEL_TASK_INTERNAL_H
#define _MINUX_KERNEL_TASK_INTERNAL_H

#include <minux/list.h>
#include <minux/task.h>

extern struct task_struct boot_task;
extern struct list_head all_tasks;

static inline bool task_is_user(const struct task_struct *task)
{
	return task->pgid > 0;
}

void init_task_lists(struct task_struct *task);
void *task_stack_top(const struct task_struct *task);
void task_reap_dead(struct task_struct *task);
void finish_task_switch(void);
void task_enqueue_runnable_locked(struct task_struct *task);
void task_wake_interruptible_locked(struct task_struct *task);

struct task_struct *task_find_by_pid_locked(int pid);
bool task_pgid_exists_locked(int pgid);

#endif /* _MINUX_KERNEL_TASK_INTERNAL_H */
