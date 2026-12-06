#include <minux/buddy.h>
#include <minux/errno.h>
#include <minux/irq.h>
#include <minux/signal.h>
#include <minux/slab.h>
#include <minux/task.h>
#include <minux/time.h>
#include <minux/timer.h>
#include <minux/wait.h>
#include "test.h"

#define NS_PER_MS 1000000ULL

struct ordered_wait {
	u64 deadline, woke_at;
	unsigned int id, *order, *count;
	int result;
};

static void wait_in_order(void *arg)
{
	struct ordered_wait *wait = arg;
	unsigned long flags = arch_local_irq_save();

	wait->result = wait_event_interruptible_until(NULL, NULL, NULL, wait->deadline);
	wait->woke_at = monotonic_time_ns();
	wait->order[(*wait->count)++] = wait->id;
	arch_local_irq_restore(flags);
}

static void test_deadline_order(void)
{
	unsigned int order[2] = { 0 }, count = 0;
	unsigned long flags = arch_local_irq_save();
	u64 now = monotonic_time_ns();
	struct ordered_wait later = { .deadline = now + 40 * NS_PER_MS,
				      .id = 1, .order = order, .count = &count };
	struct ordered_wait earlier = { .deadline = now + 10 * NS_PER_MS,
					.id = 2, .order = order, .count = &count };
	struct task_struct *a = task_create(wait_in_order, &later);
	struct task_struct *b = task_create(wait_in_order, &earlier);

	check(a && b, "timer: create sleepers with the later deadline queued first");
	if (!a || !b) {
		task_destroy(a);
		task_destroy(b);
		arch_local_irq_restore(flags);
		return;
	}
	arch_local_irq_restore(flags);

	while (count < 2)
		task_idle_once();
	check(order[0] == earlier.id && order[1] == later.id,
	      "timer: tasks resume in deadline order");
	check(earlier.result == -ETIMEDOUT && later.result == -ETIMEDOUT &&
	      earlier.woke_at >= earlier.deadline && later.woke_at >= later.deadline,
	      "timer: sub-tick waits do not expire early");
}

struct interrupted_sleep {
	struct task_struct *sleeper;
	struct minux_timespec remaining;
	int result;
	bool was_asleep, done;
};

static void sleep_until_signal(void *arg)
{
	struct interrupted_sleep *probe = arg;
	const struct minux_timespec req = { .tv_sec = 2 };

	probe->result = nanosleep_interruptible(&req, &probe->remaining);
	probe->done = true;
}

static void interrupt_sleep(void *arg)
{
	struct interrupted_sleep *probe = arg;
	const struct minux_timespec delay = { .tv_nsec = 5 * NS_PER_MS };

	nanosleep_interruptible(&delay, NULL);
	unsigned long flags = arch_local_irq_save();

	probe->was_asleep = !probe->done && probe->sleeper->state == TASK_INTERRUPTIBLE;
	if (probe->was_asleep) {
		probe->sleeper->sig_pending |= 1ULL << (SIGINT - 1);
		task_wake_interruptible(probe->sleeper);
	}
	arch_local_irq_restore(flags);
}

static void test_sleep_interruption(void)
{
	struct interrupted_sleep probe = { 0 };
	unsigned long flags = arch_local_irq_save();
	struct task_struct *sender;

	probe.sleeper = task_create(sleep_until_signal, &probe);
	sender = task_create(interrupt_sleep, &probe);
	check(probe.sleeper && sender, "nanosleep: create a sleeper and signal sender");
	if (!probe.sleeper || !sender) {
		task_destroy(probe.sleeper);
		task_destroy(sender);
		arch_local_irq_restore(flags);
		return;
	}
	arch_local_irq_restore(flags);

	while (!probe.done)
		task_idle_once();
	check(probe.was_asleep && probe.result == -EINTR,
	      "nanosleep: a pending unmasked signal interrupts an active sleep");
	check(probe.remaining.tv_sec >= 0 && probe.remaining.tv_sec < 2 &&
	      (probe.remaining.tv_sec || probe.remaining.tv_nsec > 0) &&
	      (u64)probe.remaining.tv_nsec < NSEC_PER_SEC,
	      "nanosleep: interrupted sleep supplies normalized remaining time");
}

void test_time(void)
{
	u64 free_before = buddy_free_pages();
	size_t slab_before = slab_allocated_objects();

	test_deadline_order();
	test_sleep_interruption();
	check(buddy_free_pages() == free_before && slab_allocated_objects() == slab_before,
	      "timer: reclaim timed-out and interrupted tasks");
}
