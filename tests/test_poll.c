#include <minux/buddy.h>
#include <minux/errno.h>
#include <minux/irq.h>
#include <minux/signal.h>
#include <minux/syscall.h>
#include <minux/task.h>
#include "test.h"

struct poll_interrupt {
	struct task_struct *sleeper;
	bool was_waiting, done;
	long result;
};

static void wait_for_signal(void *arg)
{
	struct poll_interrupt *probe = arg;

	probe->result = sys_ppoll(0, 0, 0, 0, 0);
	probe->done = true;
}

static void interrupt_poll(void *arg)
{
	struct poll_interrupt *probe = arg;
	unsigned long irq = arch_local_irq_save();

	/* 等待线程可能在进入 ppoll 前被时钟抢占。 */
	while (!probe->done && probe->sleeper->state == TASK_RUNNABLE)
		schedule();
	probe->was_waiting = !probe->done && probe->sleeper->state == TASK_INTERRUPTIBLE;
	if (!probe->done) {
		probe->sleeper->sig_pending |= 1ULL << (SIGINT - 1);
		task_wake_interruptible(probe->sleeper);
	}
	arch_local_irq_restore(irq);
}

void test_poll(void)
{
	struct poll_interrupt probe = { 0 };
	unsigned long irq = arch_local_irq_save();
	u64 free_before = buddy_free_pages();
	struct task_struct *sender;

	probe.sleeper = task_create(wait_for_signal, &probe);
	sender = task_create(interrupt_poll, &probe);
	check(probe.sleeper && sender, "ppoll: create a waiter and signal sender");
	if (!probe.sleeper || !sender) {
		task_destroy(probe.sleeper);
		task_destroy(sender);
		arch_local_irq_restore(irq);
		return;
	}
	arch_local_irq_restore(irq);
	while (!probe.done)
		task_idle_once();
	check(probe.was_waiting && probe.result == -EINTR,
	      "ppoll: a signal wakes an indefinite wait with EINTR");
	check(buddy_free_pages() == free_before, "ppoll: reclaim interrupted tasks");
}
