#ifndef _MINUX_KERNEL_TASK_INTERNAL_H
#define _MINUX_KERNEL_TASK_INTERNAL_H

#include <minux/list.h>
#include <minux/task.h>

extern struct task_struct boot_task;
extern struct list_head user_tasks;

void init_task_lists(struct task_struct *task);
void task_reap_dead(struct task_struct *task);
void finish_task_switch(void);
void task_enqueue_runnable_locked(struct task_struct *task);
void task_wake_interruptible_locked(struct task_struct *task);

struct task_struct *task_find_by_pid_locked(int pid);
bool task_pgid_exists_locked(int pgid);
u64 task_actionable_signals(const struct task_struct *task);

#endif /* _MINUX_KERNEL_TASK_INTERNAL_H */
