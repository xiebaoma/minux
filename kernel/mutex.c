#include <minux/bug.h>
#include <minux/irq.h>
#include <minux/mutex.h>
#include "task_internal.h"

void mutex_init(struct mutex *lock)
{
	lock->owner = NULL;
	init_wait_queue(&lock->waiters);
}

static struct task_struct *mutex_current(void)
{
	struct task_struct *task = task_current();

	BUG_ON(!task || task == &boot_task);
	return task;
}

static bool mutex_available(void *arg)
{
	struct mutex *lock = arg;

	return !lock->owner;
}

static bool mutex_acquire(struct mutex *lock, bool wait)
{
	unsigned long flags = arch_local_irq_save();
	struct task_struct *task = mutex_current();

	BUG_ON(lock->owner == task);
	if (lock->owner) {
		if (!wait) {
			arch_local_irq_restore(flags);
			return false;
		}
		/* 单核下，外层关中断覆盖 wait_event 最后一次检查到登记 owner 的间隙。 */
		wait_event(&lock->waiters, mutex_available, lock);
	}
	if (!lock->waiters.tasks.next)
		init_wait_queue(&lock->waiters);
	lock->owner = task;
	arch_local_irq_restore(flags);
	return true;
}

void mutex_lock(struct mutex *lock)
{
	mutex_acquire(lock, true);
}

bool mutex_trylock(struct mutex *lock)
{
	return mutex_acquire(lock, false);
}

void mutex_unlock(struct mutex *lock)
{
	unsigned long flags = arch_local_irq_save();

	BUG_ON(lock->owner != mutex_current());
	lock->owner = NULL;
	wake_up_all(&lock->waiters);
	arch_local_irq_restore(flags);
}
