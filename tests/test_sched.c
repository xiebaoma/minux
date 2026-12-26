#include <minux/buddy.h>
#include <minux/errno.h>
#include <minux/irq.h>
#include <minux/mm.h>
#include <minux/page.h>
#include <minux/paging.h>
#include <minux/resource.h>
#include <minux/signal.h>
#include <minux/slab.h>
#include <minux/task.h>
#include <minux/wait.h>
#include "test.h"

struct schedule_probe {
	unsigned int *progress;
	unsigned int turn;
};

static void schedule_probe_entry(void *arg)
{
	const struct schedule_probe *probe = arg;

	for (unsigned int round = 0; round < 2; round++) {
		check(*probe->progress == 2 * round + probe->turn,
		      "sched: peer tasks run in FIFO order");
		(*probe->progress)++;
		schedule();
	}
}

struct irq_schedule_probe {
	unsigned long disabled_flags;
	unsigned long enabled_flags;
	bool completed;
};

static void irq_schedule_probe_entry(void *arg)
{
	struct irq_schedule_probe *probe = arg;
	unsigned long flags = arch_local_irq_save();

	check(flags == probe->enabled_flags, "sched: a new task starts with IRQs enabled");
	schedule();
	flags = arch_local_irq_save();
	check(flags == probe->disabled_flags, "sched: resuming a task preserves its disabled IRQ state");

	arch_local_irq_restore(probe->enabled_flags);
	schedule();
	flags = arch_local_irq_save();
	check(flags == probe->enabled_flags, "sched: resuming a task restores its enabled IRQ state");
	probe->completed = true;
	arch_local_irq_restore(flags);
}

static void test_schedule_irq_restore(void)
{
	struct irq_schedule_probe probe = { 0 };
	struct task_struct *worker = task_create(irq_schedule_probe_entry, &probe);
	unsigned long flags;

	check(worker != NULL, "sched: create a task to check IRQ state across switches");
	if (!worker)
		return;

	probe.disabled_flags = arch_local_irq_save();
	/* 启动自测在设备中断初始化前运行。 */
	arch_local_irq_enable();
	probe.enabled_flags = arch_local_irq_save();
	arch_local_irq_restore(probe.enabled_flags);
	schedule();
	flags = arch_local_irq_save();
	check(flags == probe.enabled_flags, "sched: boot resumes with IRQs enabled after yielding");

	schedule();
	flags = arch_local_irq_save();
	check(flags == probe.disabled_flags, "sched: boot keeps IRQs disabled when an IRQ-enabled task yields");
	schedule();
	check(probe.completed, "sched: the IRQ probe runs to completion");
	if (!probe.completed)
		task_destroy(worker);
	arch_local_irq_restore(probe.disabled_flags);
}

struct exit_probe {
	u64 free_with_tasks;
	unsigned int entries;
};

static void exit_probe_entry(void *arg)
{
	struct exit_probe *probe = arg;

	if (probe->entries == 1)
		check(buddy_free_pages() >= probe->free_with_tasks + (1UL << TASK_STACK_ORDER),
		      "sched: a new task reaps its predecessor's stack before entering");
	probe->entries++;
}

static void test_task_exit(void)
{
	struct task_struct *boot = task_current();
	u64 free_before = buddy_free_pages();

	for (unsigned int round = 0; round < 3; round++) {
		struct exit_probe probe = { 0 };
		struct task_struct *first = task_create(exit_probe_entry, &probe);
		struct task_struct *second = task_create(exit_probe_entry, &probe);

		check(first && second, "sched: create tasks that return from their entries");
		if (!first || !second) {
			task_destroy(first);
			task_destroy(second);
			return;
		}
		probe.free_with_tasks = buddy_free_pages();
		schedule();
		check(task_current() == boot && probe.entries == 2,
		      "sched: both entries return and boot resumes");
		check(buddy_free_pages() == free_before,
		      "sched: the resumed boot task reaps the last task, returning all pages");
	}
}

static void idle_probe_entry(void *arg)
{
	unsigned int *runs = arg;

	(*runs)++;
	schedule();
	(*runs)++;
}

static void test_idle_dispatch(void)
{
	struct task_struct *boot = task_current();
	u64 free_before = buddy_free_pages();
	unsigned int runs[2] = { 0 };
	struct task_struct *first = task_create(idle_probe_entry, &runs[0]);
	struct task_struct *second = task_create(idle_probe_entry, &runs[1]);

	check(first && second, "sched: create two tasks for the idle path");
	if (!first || !second) {
		task_destroy(first);
		task_destroy(second);
		return;
	}

	task_idle_once();
	check(task_current() == boot && runs[0] == 2 && runs[1] == 2,
	      "sched: idle resumes only after both tasks have yielded and exited");
	if (runs[0] < 2)
		task_destroy(first);
	if (runs[1] < 2)
		task_destroy(second);
	check(buddy_free_pages() == free_before,
	      "sched: idle fallback reaps the last task and returns all pages");
}

struct wait_probe {
	struct wait_queue queue;
	bool ready;
	unsigned int woken;
};

struct wait_worker {
	struct wait_probe *probe;
	unsigned int turn;
};

static bool wait_probe_ready(void *arg)
{
	const struct wait_probe *probe = arg;

	return probe->ready;
}

static void wait_probe_entry(void *arg)
{
	const struct wait_worker *worker = arg;
	struct wait_probe *probe = worker->probe;
	unsigned long enabled = arch_local_irq_save();
	unsigned long expected = arch_local_irq_save();
	unsigned long flags;

	if (worker->turn == 0)
		expected = enabled;
	arch_local_irq_restore(expected);

	wait_event(&probe->queue, wait_probe_ready, probe);
	flags = arch_local_irq_save();
	check(flags == expected, "wait: sleeping preserves the caller's IRQ state");
	check(probe->ready && probe->woken == worker->turn,
	      "wait: waiters resume in FIFO order after the condition is true");
	probe->woken++;
	arch_local_irq_restore(enabled);
}

static void test_wait_queue(void)
{
	struct wait_probe probe = { 0 };
	struct wait_worker workers[] = { { &probe, 0 }, { &probe, 1 } };
	struct task_struct *first, *second;
	u64 free_before = buddy_free_pages();

	init_wait_queue(&probe.queue);
	first = task_create(wait_probe_entry, &workers[0]);
	second = task_create(wait_probe_entry, &workers[1]);
	check(first && second, "wait: create two waiters");
	if (!first || !second) {
		task_destroy(first);
		task_destroy(second);
		return;
	}

	task_idle_once();
	check(probe.woken == 0 && first->state == TASK_BLOCKED && second->state == TASK_BLOCKED,
	      "wait: both waiters block and return control to idle");
	wake_up_all(&probe.queue);
	task_idle_once();
	check(probe.woken == 0, "wait: waking before the condition is true puts waiters back to sleep");

	probe.ready = true;
	wake_up_all(&probe.queue);
	task_idle_once();
	check(probe.woken == 2 && list_empty(&probe.queue.tasks),
	      "wait: wake-up runs both waiters and drains the queue");
	check(buddy_free_pages() == free_before, "wait: exiting waiters return their stack pages");
}

struct intr_wait_probe {
	struct wait_queue queue;
	bool ready;
	int first_ret;
	int second_ret;
	int immediate_ret;
	unsigned int step;
};

static bool intr_wait_ready(void *arg)
{
	const struct intr_wait_probe *probe = arg;

	return probe->ready;
}

static void intr_wait_entry(void *arg)
{
	struct intr_wait_probe *probe = arg;
	unsigned long enabled = arch_local_irq_save();
	unsigned long disabled = arch_local_irq_save();

	/* 首次进入睡眠，由观察线程测试忽略/屏蔽信号与有效信号唤醒。 */
	probe->step = 1;
	probe->first_ret = wait_event_interruptible(&probe->queue, intr_wait_ready, probe);
	check(arch_local_irq_save() == disabled,
	      "wait: interruptible wake-up preserves the caller's IRQ state");

	/* 待处理信号尚未清除时再次等待，应立即返回 -EINTR 而不入睡。 */
	probe->step = 2;
	probe->immediate_ret = wait_event_interruptible(&probe->queue, intr_wait_ready, probe);

	/* 清除待处理信号后再次睡眠，等待正常条件唤醒。 */
	task_current()->sig_pending = 0;
	probe->step = 3;
	probe->second_ret = wait_event_interruptible(&probe->queue, intr_wait_ready, probe);
	probe->step = 4;
	arch_local_irq_restore(enabled);
}

static void unintr_wait_entry(void *arg)
{
	struct wait_probe *probe = arg;

	wait_event(&probe->queue, wait_probe_ready, probe);
	probe->woken++;
}

static void test_wait_interruptible(void)
{
	struct intr_wait_probe probe = { .first_ret = 99, .second_ret = 99, .immediate_ret = 99 };
	struct wait_probe unintr = { 0 };
	struct task_struct *intr_task, *unintr_task;
	const u64 sig_bit = 1ULL << 1; /* 信号 2（SIGINT）对应位。 */
	u64 free_before = buddy_free_pages();

	init_wait_queue(&probe.queue);
	init_wait_queue(&unintr.queue);
	intr_task = task_create(intr_wait_entry, &probe);
	unintr_task = task_create(unintr_wait_entry, &unintr);
	check(intr_task && unintr_task, "wait: create interruptible and uninterruptible waiters");
	if (!intr_task || !unintr_task) {
		task_destroy(intr_task);
		task_destroy(unintr_task);
		return;
	}

	task_idle_once();
	check(probe.step == 1 && intr_task->state == TASK_INTERRUPTIBLE &&
	      unintr_task->state == TASK_BLOCKED,
	      "wait: interruptible and uninterruptible tasks enter distinct sleep states");

	/* SIGCHLD 默认忽略，显式 SIG_IGN 或 sig_blocked 均不得以 -EINTR 打断睡眠。 */
	intr_task->sig_pending = (1ULL << (SIGCHLD - 1)) | sig_bit;
	intr_task->sig_ignore = sig_bit;
	task_wake_interruptible(intr_task);
	task_idle_once();
	check(probe.step == 1 && intr_task->state == TASK_INTERRUPTIBLE,
	      "wait: ignored signals do not interrupt TASK_INTERRUPTIBLE");

	intr_task->sig_ignore = 0;
	intr_task->sig_blocked = sig_bit;
	task_wake_interruptible(intr_task);
	task_idle_once();
	check(probe.step == 1 && intr_task->state == TASK_INTERRUPTIBLE,
	      "wait: blocked signals do not interrupt TASK_INTERRUPTIBLE");

	/* 不可中断等待即使存在可执行待处理信号或被虚假唤醒，也不得提前返回。 */
	unintr_task->sig_pending = sig_bit;
	task_wake_interruptible(unintr_task);
	wake_up_all(&unintr.queue);
	task_idle_once();
	check(unintr.woken == 0 && unintr_task->state == TASK_BLOCKED,
	      "wait: pending signals do not interrupt TASK_BLOCKED");

	/* 解除屏蔽并唤醒可中断等待者，应收到 -EINTR，随后无阻塞返回第二次 -EINTR 并进入第三步睡眠。 */
	intr_task->sig_blocked = 0;
	task_wake_interruptible(intr_task);
	task_idle_once();
	check(probe.first_ret == -EINTR && probe.immediate_ret == -EINTR &&
	      probe.step == 3 && intr_task->state == TASK_INTERRUPTIBLE,
	      "wait: actionable signal wakes sleeper with -EINTR and short-circuits re-entry");

	/* 无可执行信号且条件已满足时，两类等待者均正常唤醒并返回 0。 */
	probe.ready = true;
	unintr.ready = true;
	wake_up_all(&probe.queue);
	wake_up_all(&unintr.queue);
	task_idle_once();
	check(probe.step == 4 && probe.second_ret == 0 && unintr.woken == 1 &&
	      list_empty(&probe.queue.tasks) && list_empty(&unintr.queue.tasks),
	      "wait: satisfied conditions wake both interruptible and uninterruptible waiters");
	check(buddy_free_pages() == free_before,
	      "wait: interruptible test reclaims all task stacks");
}

struct rusage_thread_probe {
	struct mm_struct *mm;
	struct task_struct *first;
	struct wait_queue gate;
	uintptr_t base;
	bool release;
};

static bool rusage_probe_released(void *arg)
{
	return ((const struct rusage_thread_probe *)arg)->release;
}

static void rusage_first_thread(void *arg)
{
	struct rusage_thread_probe *probe = arg;
	struct task_struct *self = task_current();
	unsigned long flags = arch_local_irq_save();

	self->mm = probe->mm;
	arch_pgd_activate(probe->mm->pgd);
	check(mm_handle_user_fault(probe->mm, probe->base, VM_READ) &&
	      mm_handle_user_fault(probe->mm, probe->base + PAGE_SIZE, VM_WRITE),
	      "rusage: first thread faults two demand-zero pages");
	schedule();
	wait_event(&probe->gate, rusage_probe_released, probe);
	self->mm = NULL;
	arch_pgd_activate(NULL);
	arch_local_irq_restore(flags);
}

static void rusage_second_thread(void *arg)
{
	struct rusage_thread_probe *probe = arg;
	struct task_struct *self = task_current();
	struct minux_rusage t1 = { 0 }, t2 = { 0 }, proc1 = { 0 }, proc2 = { 0 };
	unsigned long flags = arch_local_irq_save();

	self->mm = probe->mm;
	arch_pgd_activate(probe->mm->pgd);
	check(mm_user_page(probe->mm, probe->base + 2 * PAGE_SIZE, VM_READ) &&
	      mm_user_page(probe->mm, probe->base + 3 * PAGE_SIZE, VM_WRITE) &&
	      mm_handle_user_fault(probe->mm, probe->base + 4 * PAGE_SIZE, VM_READ),
	      "rusage: second thread faults three more pages in the shared mm");
	task_account_fault(probe->mm, true);
	schedule();

	check(task_getrusage(probe->first, RUSAGE_THREAD, &t1) == 0 &&
	      t1.ru_minflt == 2 && t1.ru_majflt == 0 &&
	      t1.ru_nvcsw == 1 && t1.ru_nivcsw == 1,
	      "rusage: RUSAGE_THREAD isolates the first thread's faults and switches");
	check(task_getrusage(self, RUSAGE_THREAD, &t2) == 0 &&
	      t2.ru_minflt == 3 && t2.ru_majflt == 1 &&
	      t2.ru_nvcsw == 0 && t2.ru_nivcsw == 1,
	      "rusage: RUSAGE_THREAD isolates the second thread's minor and major faults");
	check(task_getrusage(probe->first, RUSAGE_SELF, &proc1) == 0 &&
	      task_getrusage(self, RUSAGE_SELF, &proc2) == 0 &&
	      proc1.ru_minflt == 5 && proc1.ru_majflt == 1 &&
	      proc1.ru_nvcsw == 1 && proc1.ru_nivcsw == 2 &&
	      proc2.ru_minflt == 5 && proc2.ru_majflt == 1,
	      "rusage: RUSAGE_SELF aggregates faults and switches across threads sharing an mm");

	self->mm = NULL;
	arch_pgd_activate(NULL);
	probe->release = true;
	wake_up_all(&probe->gate);
	arch_local_irq_restore(flags);
}

static void test_task_rusage(void)
{
	struct minux_rusage ru = { 0 };
	struct rusage_thread_probe probe = { .base = arch_user_base() };
	struct task_struct *second;
	u64 free_before = buddy_free_pages();
	size_t slab_before = slab_allocated_objects();

	check(task_getrusage(NULL, RUSAGE_SELF, &ru) == -EINVAL &&
	      task_getrusage(task_current(), RUSAGE_SELF, NULL) == -EINVAL &&
	      task_getrusage(task_current(), -2, &ru) == -EINVAL &&
	      task_getrusage(task_current(), 2, &ru) == -EINVAL,
	      "rusage: reject NULL pointers and unsupported who selectors");

	probe.mm = mm_alloc();
	check(probe.mm &&
	      mm_add_vma(probe.mm, probe.base, probe.base + 5 * PAGE_SIZE,
			 VM_READ | VM_WRITE | VM_ANON),
	      "rusage: prepare a shared anonymous address space for two threads");
	if (!probe.mm)
		return;

	init_wait_queue(&probe.gate);
	probe.first = task_create(rusage_first_thread, &probe);
	second = task_create(rusage_second_thread, &probe);
	check(probe.first && second, "rusage: create two threads sharing an mm");
	if (probe.first && second) {
		task_idle_once();
		check(probe.release, "rusage: both threads complete fault and switch accounting");
	} else {
		task_destroy(probe.first);
		task_destroy(second);
	}
	mm_destroy(probe.mm);
	check(buddy_free_pages() == free_before && slab_allocated_objects() == slab_before,
	      "rusage: reclaim shared mm, page tables, data pages and thread stacks");
}

void test_sched(void)
{
	struct task_struct *boot = task_current();
	struct task_struct *first, *second;
	unsigned int progress = 0;
	struct schedule_probe probes[] = {
		{ .progress = &progress, .turn = 0 },
		{ .progress = &progress, .turn = 1 },
	};
	u64 free_before = buddy_free_pages();

	schedule();
	check(task_current() == boot && boot->state == TASK_RUNNING,
	      "sched: an empty run queue keeps the current task running");

	first = task_create(schedule_probe_entry, &probes[0]);
	second = task_create(schedule_probe_entry, &probes[1]);
	check(first && second, "sched: create two runnable tasks");
	if (first && second) {
		schedule();
		check(task_current() == boot && progress == 2,
		      "sched: both peers run before the boot task resumes");
		schedule();
		check(task_current() == boot && progress == 4,
		      "sched: yielding puts each task at the tail for the next round");
	}

	if (first)
		check(task_destroy(first), "sched: remove the first queued task");
	if (second)
		check(task_destroy(second), "sched: remove the second queued task");
	schedule();
	check(task_current() == boot && buddy_free_pages() == free_before,
	      "sched: cleanup leaves an empty run queue and returns the task pages");
	test_schedule_irq_restore();
	test_task_exit();
	/* 启动任务从这里开始承担 idle 角色。 */
	test_idle_dispatch();
	test_wait_queue();
	test_wait_interruptible();
	test_task_rusage();
}
