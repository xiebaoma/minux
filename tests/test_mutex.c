#include <minux/buddy.h>
#include <minux/irq.h>
#include <minux/mutex.h>
#include <minux/slab.h>
#include <minux/task.h>
#include <minux/timer.h>
#include "test.h"

#define ROUNDS 64

static DEFINE_MUTEX(lock);

struct mutex_probe {
	struct wait_queue gate;
	bool release;
	unsigned int count;
};

static bool release_owner(void *arg)
{
	struct mutex_probe *probe = arg;

	return probe->release;
}

static void owner(void *arg)
{
	struct mutex_probe *probe = arg;
	struct mutex local;
	unsigned long flags = arch_local_irq_save();

	mutex_init(&local);
	check(mutex_trylock(&local) && local.owner == task_current(),
	      "mutex: trylock acquires an idle dynamic lock");
	mutex_unlock(&local);
	check(!local.owner && !arch_local_irq_save(),
	      "mutex: trylock and unlock preserve disabled IRQs");
	arch_local_irq_restore(flags);

	mutex_lock(&lock);
	check(arch_local_irq_save() == flags && flags != 0,
	      "mutex: uncontended acquisition restores enabled IRQs");
	arch_local_irq_restore(flags);
	wait_event(&probe->gate, release_owner, probe);

	/* 在等待者运行前重新拿到锁，再由时钟抢占，让它们重新检查条件。 */
	flags = arch_local_irq_save();
	mutex_unlock(&lock);
	check(!lock.owner && list_empty(&lock.waiters.tasks),
	      "mutex: unlock releases ownership and wakes all waiters");
	mutex_lock(&lock);
	unsigned long tick = timer_ticks();

	arch_local_irq_restore(flags);
	while (timer_ticks() == tick)
		;
	check(lock.owner == task_current() && !probe->count && !list_empty(&lock.waiters.tasks),
	      "mutex: timer preempts owner and woken contenders block again");
	mutex_unlock(&lock);
}

static void contender(void *arg)
{
	struct mutex_probe *probe = arg;
	unsigned long flags = arch_local_irq_save();
	bool preserved = true;

	check(!mutex_trylock(&lock) && !arch_local_irq_save(),
	      "mutex: contended trylock returns immediately with IRQs still disabled");
	for (unsigned int i = 0; i < ROUNDS; i++) {
		/* 第一轮关中断阻塞，之后交替检查两种调用环境。 */
		unsigned long expected = i % 2 ? flags : 0;

		arch_local_irq_restore(expected);
		mutex_lock(&lock);
		unsigned int count = probe->count;

		schedule();
		preserved &= lock.owner == task_current() && arch_local_irq_save() == expected;
		arch_local_irq_restore(expected);
		probe->count = count + 1;
		mutex_unlock(&lock);
		preserved &= arch_local_irq_save() == expected;
		arch_local_irq_restore(flags);
		schedule();
	}
	flags = arch_local_irq_save();
	check(preserved, "mutex: owner and IRQ state survive contention and scheduling");
	arch_local_irq_restore(flags);
}

void test_mutex(void)
{
	struct mutex_probe probe = { 0 };
	unsigned long flags = arch_local_irq_save();
	u64 pages = buddy_free_pages();
	size_t objects = slab_allocated_objects();
	struct task_struct *holder, *a, *b;

	init_wait_queue(&probe.gate);
	holder = task_create(owner, &probe);
	check(holder != NULL, "mutex: create owner");
	if (!holder)
		goto out;
	task_idle_once();
	check(lock.owner == holder && holder->state == TASK_BLOCKED,
	      "mutex: sleeping task retains ownership");

	a = task_create(contender, &probe);
	b = task_create(contender, &probe);
	check(a && b, "mutex: create two contenders");
	if (a && b) {
		task_idle_once();
		check(a->state == TASK_BLOCKED && b->state == TASK_BLOCKED && !probe.count,
		      "mutex: both contenders sleep until unlock");
	} else {
		task_destroy(a);
		task_destroy(b);
	}
	probe.release = true;
	wake_up_all(&probe.gate);
	task_idle_once();
	check(probe.count == 2 * ROUNDS, "mutex: no lost increments across repeated contention");
	check(!lock.owner && list_empty(&lock.waiters.tasks), "mutex: no owner or waiters remain");
	check(buddy_free_pages() == pages && slab_allocated_objects() == objects,
	      "mutex: reclaim all tasks and stacks");
out:
	arch_local_irq_restore(flags);
}
