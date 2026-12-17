#include <minux/errno.h>
#include <minux/irq.h>
#include <minux/limits.h>
#include <minux/printk.h>
#include <minux/signal.h>
#include <minux/stddef.h>
#include <minux/syscall.h>
#include <minux/task.h>
#include <minux/uaccess.h>
#include "task_internal.h"

_Static_assert(sizeof(minux_sigset_t) == 8, "minux_sigset_t ABI size");
_Static_assert(offsetof(struct minux_sigaction, sa_handler) == 0 &&
	       offsetof(struct minux_sigaction, sa_flags) == 8,
	       "minux_sigaction ABI layout");
#ifdef __x86_64__
_Static_assert(sizeof(struct minux_sigaction) == 32 &&
	       offsetof(struct minux_sigaction, sa_restorer) == 16 &&
	       offsetof(struct minux_sigaction, sa_mask) == 24,
	       "x86-64 sigaction ABI layout");
#else
_Static_assert(sizeof(struct minux_sigaction) == 24 &&
	       offsetof(struct minux_sigaction, sa_mask) == 16,
	       "RV64 sigaction ABI layout");
#endif

static inline u64 sig_bit(int sig)
{
	return 1ULL << (sig - 1);
}

#define SIG_KERNEL_ONLY_MASK (sig_bit(SIGKILL) | sig_bit(SIGSTOP))

static u64 actionable_signals(const struct task_struct *task)
{
	u64 ignored;

	if (!task)
		return 0;
	ignored = task->sig_ignore | sig_bit(SIGCHLD);
	return task->sig_pending & ~task->sig_blocked & ~ignored;
}

bool signal_has_pending(const struct task_struct *task)
{
	return actionable_signals(task) != 0;
}

static void signal_send_task_locked(struct task_struct *task, int sig)
{
	u64 bit = sig_bit(sig);
	bool ignored, blocked;

	if (!task || !task->mm || task->state == TASK_DEAD || task->state == TASK_ZOMBIE)
		return;
	ignored = ((task->sig_ignore | sig_bit(SIGCHLD)) & bit) != 0;
	blocked = (task->sig_blocked & bit) != 0;
	if (ignored && !blocked)
		return;
	task->sig_pending |= bit;
	if (!blocked)
		task_wake_interruptible_locked(task);
}

int signal_send_pid(int pid, int sig)
{
	struct task_struct *target;
	unsigned long flags;

	if (pid <= 0 || sig < 0 || sig > _NSIG)
		return -EINVAL;

	flags = arch_local_irq_save();
	target = task_find_by_pid_locked(pid);
	if (!target) {
		arch_local_irq_restore(flags);
		return -ESRCH;
	}
	if (sig > 0)
		signal_send_task_locked(target, sig);
	arch_local_irq_restore(flags);
	return 0;
}

int signal_send_pgid(int pgid, int sig)
{
	struct task_struct *task;
	unsigned long flags;
	bool matched = false;

	if (pgid <= 0 || sig < 0 || sig > _NSIG)
		return -EINVAL;

	flags = arch_local_irq_save();
	list_for_each_entry(task, &all_tasks, task_node) {
		if (task->pgid != pgid)
			continue;
		matched = true;
		if (sig > 0)
			signal_send_task_locked(task, sig);
	}
	arch_local_irq_restore(flags);
	return matched ? 0 : -ESRCH;
}

static int signal_send_all(int sig)
{
	struct task_struct *current = task_current();
	struct task_struct *task;
	unsigned long flags;
	bool matched = false;

	flags = arch_local_irq_save();
	list_for_each_entry(task, &all_tasks, task_node) {
		if (!task_is_user(task) || task->pid <= 1 || task == current)
			continue;
		matched = true;
		if (sig > 0)
			signal_send_task_locked(task, sig);
	}
	arch_local_irq_restore(flags);
	return matched ? 0 : -ESRCH;
}

long sys_kill(int pid, int sig)
{
	if (sig < 0 || sig > _NSIG)
		return -EINVAL;
	if (pid > 0)
		return signal_send_pid(pid, sig);
	if (pid == 0)
		return signal_send_pgid(task_current()->pgid, sig);
	if (pid == -1)
		return signal_send_all(sig);
	if (pid == INT_MIN)
		return -ESRCH;
	return signal_send_pgid(-pid, sig);
}

long sys_rt_sigaction(int sig, uintptr_t act, uintptr_t oldact, size_t sigsetsize)
{
	struct task_struct *task = task_current();
	struct minux_sigaction new_act, prev_act;
	unsigned long flags;
	u64 bit;

	if (sigsetsize != sizeof(minux_sigset_t) || sig < 1 || sig > _NSIG)
		return -EINVAL;
	bit = sig_bit(sig);
	if (act) {
		if (bit & SIG_KERNEL_ONLY_MASK)
			return -EINVAL;
		if (copy_from_user(&new_act, act, sizeof(new_act)))
			return -EFAULT;
		if ((new_act.sa_handler != SIG_DFL && new_act.sa_handler != SIG_IGN) ||
		    new_act.sa_flags)
			return -EINVAL;
	}

	flags = arch_local_irq_save();
	prev_act = (struct minux_sigaction){
		.sa_handler = (task->sig_ignore & bit) ? SIG_IGN : SIG_DFL,
	};
	arch_local_irq_restore(flags);

	if (oldact && copy_to_user_exact(oldact, &prev_act, sizeof(prev_act)))
		return -EFAULT;

	if (act) {
		flags = arch_local_irq_save();
		if (new_act.sa_handler == SIG_IGN) {
			task->sig_ignore |= bit;
			task->sig_pending &= ~bit;
		} else {
			task->sig_ignore &= ~bit;
		}
		arch_local_irq_restore(flags);
	}
	return 0;
}

long sys_rt_sigprocmask(int how, uintptr_t set, uintptr_t oldset, size_t sigsetsize)
{
	struct task_struct *task = task_current();
	minux_sigset_t new_set = 0, prev_set;
	unsigned long flags;

	if (sigsetsize != sizeof(minux_sigset_t))
		return -EINVAL;
	if (set) {
		if (how != SIG_BLOCK && how != SIG_UNBLOCK && how != SIG_SETMASK)
			return -EINVAL;
		if (copy_from_user(&new_set, set, sizeof(new_set)))
			return -EFAULT;
		new_set &= ~SIG_KERNEL_ONLY_MASK;
	}

	flags = arch_local_irq_save();
	prev_set = task->sig_blocked;
	arch_local_irq_restore(flags);

	if (oldset && copy_to_user_exact(oldset, &prev_set, sizeof(prev_set)))
		return -EFAULT;

	if (set) {
		flags = arch_local_irq_save();
		switch (how) {
		case SIG_BLOCK:
			task->sig_blocked |= new_set;
			break;
		case SIG_UNBLOCK:
			task->sig_blocked &= ~new_set;
			break;
		case SIG_SETMASK:
			task->sig_blocked = new_set;
			break;
		}
		task->sig_blocked &= ~SIG_KERNEL_ONLY_MASK;
		task->sig_pending &= ~((task->sig_ignore | sig_bit(SIGCHLD)) & ~task->sig_blocked);
		arch_local_irq_restore(flags);
	}
	return 0;
}

long sys_rt_sigpending(uintptr_t set, size_t sigsetsize)
{
	struct task_struct *task = task_current();
	minux_sigset_t pending;

	if (sigsetsize > sizeof(pending))
		return -EINVAL;
	unsigned long flags = arch_local_irq_save();
	pending = task->sig_pending & task->sig_blocked;
	arch_local_irq_restore(flags);
	return copy_to_user_exact(set, &pending, sigsetsize) ? -EFAULT : 0;
}

void signal_set_wait_mask(minux_sigset_t mask)
{
	struct task_struct *task = task_current();

	task->sig_saved_mask = task->sig_blocked;
	task->sig_blocked = mask & ~SIG_KERNEL_ONLY_MASK;
	task->sig_restore_mask = true;
}

void signal_restore_wait_mask(void)
{
	struct task_struct *task = task_current();

	if (task->sig_restore_mask) {
		task->sig_blocked = task->sig_saved_mask;
		task->sig_restore_mask = false;
	}
}

void signal_deliver_pending(void)
{
	struct task_struct *task = task_current();
	unsigned long flags;
	u64 actionable;
	int sig;

	if (!task || !task->mm)
		return;

	flags = arch_local_irq_save();
	task->sig_pending &= ~((task->sig_ignore | sig_bit(SIGCHLD)) & ~task->sig_blocked);
	actionable = actionable_signals(task);
	/* 被 ppoll 临时放行的信号必须按临时掩码选择，再恢复原掩码。 */
	signal_restore_wait_mask();
	if (!actionable) {
		arch_local_irq_restore(flags);
		return;
	}
	for (sig = 1; sig <= _NSIG; sig++) {
		if (actionable & sig_bit(sig))
			break;
	}
	task->sig_pending &= ~sig_bit(sig);
	arch_local_irq_restore(flags);

	pr_info("user task %d: signal %d\n", task->pid, sig);
	task_exit_current(sig);
}
