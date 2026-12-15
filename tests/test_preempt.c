#include <minux/timer.h>
#include <minux/buddy.h>
#include <minux/errno.h>
#include <minux/irq.h>
#include <minux/printk.h>
#include <minux/task.h>
#include <minux/wait.h>
#include "test.h"

struct preempt_worker {
	struct preempt_worker *peer;
	volatile bool started;
	volatile bool saw_peer;
	bool saw_peer_resume;
	bool irqs_preserved;
};

static void preempt_worker_entry(void *arg)
{
	struct preempt_worker *worker = arg;
	unsigned long flags = arch_local_irq_save();
	unsigned long disabled = arch_local_irq_save();
	unsigned long start = timer_ticks();
	unsigned long resumed_flags;

	arch_local_irq_restore(flags);
	if (flags == disabled)
		return;
	worker->started = true;
	/* 两个线程都不主动让出 CPU，且各自等待对方观察到自己的进展。 */
	while (!worker->peer->started && timer_ticks() - start < 3)
		;
	worker->saw_peer = worker->peer->started;
	while (worker->saw_peer && !worker->peer->saw_peer && timer_ticks() - start < 3)
		;
	worker->saw_peer_resume = worker->peer->saw_peer;
	resumed_flags = arch_local_irq_save();
	worker->irqs_preserved = resumed_flags == flags;
	arch_local_irq_restore(resumed_flags);
}

#define PREEMPT_SLEEP_NS (40 * 1000000ULL)

struct preempt_deadline {
	volatile bool busy;
	volatile bool done;
	bool woke_while_busy;
	int result;
	u64 waited_ns;
	unsigned long ticks_waited;
};

static void deadline_sleeper(void *arg)
{
	struct preempt_deadline *probe = arg;
	unsigned long flags = arch_local_irq_save();
	unsigned long tick = timer_ticks();
	u64 start = monotonic_time_ns();

	probe->result = wait_event_interruptible_until(NULL, NULL, NULL, start + PREEMPT_SLEEP_NS);
	probe->waited_ns = monotonic_time_ns() - start;
	probe->ticks_waited = timer_ticks() - tick;
	probe->woke_while_busy = probe->busy;
	probe->done = true;
	arch_local_irq_restore(flags);
}

static void busy_during_sleep(void *arg)
{
	struct preempt_deadline *probe = arg;
	unsigned long tick = timer_ticks();

	probe->busy = true;
	while (!probe->done && timer_ticks() - tick < 3)
		;
	probe->busy = false;
}

static void test_deadline_preempt(void)
{
	struct preempt_deadline probe = { 0 };
	unsigned long tick = timer_ticks();

	/* Start just after a tick so the deadline can preempt between ticks. */
	while (timer_ticks() == tick)
		task_idle_once();
	unsigned long flags = arch_local_irq_save();
	u64 free_before = buddy_free_pages();
	struct task_struct *sleeper = task_create(deadline_sleeper, &probe);
	struct task_struct *busy = task_create(busy_during_sleep, &probe);

	check(sleeper && busy, "preempt: create a sleeper and a CPU-bound thread");
	if (!sleeper || !busy) {
		task_destroy(sleeper);
		task_destroy(busy);
		arch_local_irq_restore(flags);
		return;
	}
	task_idle_once();
	arch_local_irq_restore(flags);
	while (!probe.done)
		task_idle_once();

	check(probe.result == -ETIMEDOUT && probe.waited_ns >= PREEMPT_SLEEP_NS,
	      "preempt: sleeper resumes at or after its deadline");
	check(probe.woke_while_busy && probe.ticks_waited == 0,
	      "preempt: the deadline interrupts busy work before the next periodic tick");
	check(buddy_free_pages() == free_before, "preempt: both deadline test stacks are reclaimed");
	pr_info("preempt: deadline_ns=%llu resumed_ns=%llu periodic_ticks=%lu busy=%d\n",
		PREEMPT_SLEEP_NS, probe.waited_ns, probe.ticks_waited, probe.woke_while_busy);
}

void test_preempt(void)
{
	struct preempt_worker first = { 0 };
	struct preempt_worker second = { .peer = &first };
	unsigned long flags = arch_local_irq_save();
	unsigned long start = timer_ticks();
	u64 free_before = buddy_free_pages();
	struct task_struct *a, *b;

	first.peer = &second;
	a = task_create(preempt_worker_entry, &first);
	b = task_create(preempt_worker_entry, &second);
	check(a && b, "preempt: create two CPU-bound threads");
	if (a && b) {
		task_idle_once();
		unsigned long elapsed = timer_ticks() - start;

		check(first.saw_peer_resume && second.saw_peer_resume && elapsed >= 2,
		      "preempt: both threads make progress through timer preemption alone");
		check(first.irqs_preserved && second.irqs_preserved,
		      "preempt: interrupt state survives trap return");
		pr_info("preempt: two CPU-bound threads elapsed_ticks=%lu\n", elapsed);
	} else {
		task_destroy(a);
		task_destroy(b);
	}
	check(buddy_free_pages() == free_before, "preempt: both stacks are reclaimed");
	arch_local_irq_restore(flags);
	test_deadline_preempt();
}
