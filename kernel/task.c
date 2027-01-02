#include <minux/buddy.h>
#include <minux/bug.h>
#include <minux/errno.h>
#include <minux/irq.h>
#include <minux/limits.h>
#include <minux/mm.h>
#include <minux/mm_profile.h>
#include <minux/page.h>
#include <minux/procfs.h>
#include <minux/resource.h>
#include <minux/signal.h>
#include <minux/slab.h>
#include <minux/stddef.h>
#include <minux/string.h>
#include <minux/switch_to.h>
#include <minux/task.h>
#include <minux/timer.h>
#include <minux/tty.h>
#include <minux/wait.h>
#include "task_internal.h"

struct minux_mm_usage *active_mm_usage;

static u64 profile_begin(struct minux_mm_usage *phase)
{
	active_mm_usage = phase;
	return monotonic_time_ns();
}

static void profile_end(u64 start)
{
	active_mm_usage->elapsed_ns = monotonic_time_ns() - start;
	active_mm_usage = NULL;
}

_Static_assert(sizeof(struct minux_timeval) == 16 &&
	       offsetof(struct minux_timeval, tv_usec) == 8,
	       "minux_timeval ABI layout");
_Static_assert(offsetof(struct minux_rusage, ru_mm_dup) == LINUX_RUSAGE_SIZE &&
	       sizeof(struct minux_rusage) == 240 &&
	       offsetof(struct minux_rusage, ru_minflt) == 64 &&
	       offsetof(struct minux_rusage, ru_majflt) == 72 &&
	       offsetof(struct minux_rusage, ru_nvcsw) == 128 &&
	       offsetof(struct minux_rusage, ru_nivcsw) == 136,
	       "minux_rusage ABI layout");

struct list_head all_tasks;
static unsigned int next_pid = 1;

static size_t user_task_count;
static void (*user_exit_observer)(int pid, int status, void *arg);
static void *user_exit_observer_arg;

bool task_has_user_tasks(void)
{
	unsigned long flags = arch_local_irq_save();
	bool has_user = user_task_count != 0;

	arch_local_irq_restore(flags);
	return has_user;
}

void task_set_user_exit_observer(void (*observer)(int pid, int status, void *arg), void *arg)
{
	unsigned long flags = arch_local_irq_save();

	user_exit_observer = observer;
	user_exit_observer_arg = observer ? arg : NULL;
	arch_local_irq_restore(flags);
}

void init_task_lists(struct task_struct *task)
{
	INIT_LIST_HEAD(&task->run_list);
	INIT_LIST_HEAD(&task->task_node);
	INIT_LIST_HEAD(&task->children);
	INIT_LIST_HEAD(&task->sibling);
	init_wait_queue(&task->child_wait);
}

void *task_stack_top(const struct task_struct *task)
{
	char *base = page_address(task->stack_page);

	return base + (PAGE_SIZE << TASK_STACK_ORDER);
}

static void task_release_files(struct task_struct *task)
{
	fdtable_release(&task->files);
	vfs_fs_release(&task->fs);
}

void task_shutdown_files(void)
{
	struct task_struct *task;

	/* 单核关中断后不会再调度，最后一个引用释放时同步回收已 unlink 的 inode。 */
	list_for_each_entry(task, &all_tasks, task_node)
		task_release_files(task);
}

static void task_release_resources(struct task_struct *task)
{
	tty_task_exit(task);
	task_release_files(task);
	if (task->mm) {
		u64 start = profile_begin(&task->usage.mm_destroy);

		mm_destroy(task->mm);
		profile_end(start);
	}
	BUG_ON(!free_pages(task->stack_page, TASK_STACK_ORDER));
	task->mm = NULL;
	task->stack_page = NULL;
	task->context = NULL;
}

static void task_unpublish(struct task_struct *task)
{
	if (!list_empty(&task->task_node)) {
		list_del_init(&task->task_node);
		if (task_is_user(task)) {
			BUG_ON(!user_task_count);
			user_task_count--;
		}
	}
	if (task->pid > 0)
		procfs_forget_pid(task->pid);
}

static void detach_child(struct task_struct *child)
{
	list_del_init(&child->sibling);
	child->parent = NULL;
}

static void detach_children(struct task_struct *parent)
{
	struct task_struct *child, *next;

	list_for_each_entry_safe(child, next, &parent->children, sibling) {
		detach_child(child);
		if (child->state == TASK_ZOMBIE) {
			task_unpublish(child);
			kfree(child);
		}
	}
}

void task_reap_dead(struct task_struct *task)
{
	bool is_user = task_is_user(task);
	int pid = task->pid;
	int status = task->exit_status;

	detach_children(task);
	task_release_resources(task);
	if (task->parent) {
		task->state = TASK_ZOMBIE;
		wake_up_all(&task->parent->child_wait);
		return;
	}
	task_unpublish(task);
	kfree(task);
	if (is_user && user_exit_observer)
		user_exit_observer(pid, status, user_exit_observer_arg);
}

void task_exit_current(int status)
{
	struct task_struct *current = task_current();

	BUG_ON(current == &boot_task || current->state != TASK_RUNNING);
	/* 最后一个文件或 cwd 可能触发磁盘回收，不能交给切换后的 idle。 */
	task_release_files(current);
	arch_local_irq_save();
	current->exit_status = status;
	current->state = TASK_DEAD;
	schedule();
	BUG();
}

static void task_start(void) __noreturn;

static void task_start(void)
{
	struct task_struct *task = task_current();

	/* 新线程直接进入这里，没有挂起的 task_switch() 可以返回。 */
	finish_task_switch();
	if (task->mm) {
		signal_deliver_pending();
		arch_enter_user(task_stack_top(task));
	}

	arch_local_irq_enable();
	task->entry(task->arg);
	task_exit_current(0);
}

static struct task_struct *task_alloc(void)
{
	struct task_struct *task = kzalloc(sizeof(*task));

	if (!task)
		return NULL;
	task->stack_page = alloc_pages(TASK_STACK_ORDER);
	if (!task->stack_page) {
		kfree(task);
		return NULL;
	}

	init_task_lists(task);
	return task;
}

static void init_task_comm(struct task_struct *task, const char *name)
{
	const char *src = (name && *name) ? name : "kthread";

	strncpy(task->comm, src, sizeof(task->comm) - 1);
	task->comm[sizeof(task->comm) - 1] = '\0';
}

static void task_publish(struct task_struct *task)
{
	unsigned long flags = arch_local_irq_save();

	list_add_tail(&task->task_node, &all_tasks);
	if (task_is_user(task))
		user_task_count++;
	if (task->parent)
		list_add_tail(&task->sibling, &task->parent->children);
	task_enqueue_runnable_locked(task);
	arch_local_irq_restore(flags);
}

struct task_struct *task_create_named(const char *name, void (*entry)(void *), void *arg)
{
	struct task_struct *task;
	unsigned long flags;

	if (!entry)
		return NULL;
	task = task_alloc();
	if (!task)
		return NULL;

	flags = arch_local_irq_save();
	if (next_pid <= INT_MAX)
		task->pid = next_pid++;
	if (!task->pid) {
		arch_local_irq_restore(flags);
		task_release_resources(task);
		kfree(task);
		return NULL;
	}
	init_task_comm(task, name);
	task->entry = entry;
	task->arg = arg;
	task->context = arch_init_thread(task_stack_top(task), task_start);
	task_publish(task);
	arch_local_irq_restore(flags);
	return task;
}

struct task_struct *task_create(void (*entry)(void *), void *arg)
{
	return task_create_named(NULL, entry, arg);
}

struct task_struct *task_create_user(struct mm_struct *mm, uintptr_t user_pc,
				     uintptr_t user_sp)
{
	struct task_struct *task, *current;
	unsigned long flags;

	if (!mm)
		return NULL;
	task = task_alloc();
	if (!task)
		return NULL;

	/* 从分配 PID 到发布保持关中断，使任务表按 PID 递增。 */
	flags = arch_local_irq_save();
	if (next_pid <= INT_MAX)
		task->pid = next_pid++;
	if (!task->pid) {
		arch_local_irq_restore(flags);
		task_release_resources(task);
		kfree(task);
		return NULL;
	}

	task->mm = mm;
	memcpy(task->comm, "task", sizeof("task"));
	task->pgid = task->pid;
	current = task_current();
	if (current->mm) {
		task->parent = current;
		task->pgid = current->pgid;
		vfs_fs_clone(&task->fs, &current->fs);
	} else {
		vfs_fs_init_root(&task->fs);
	}
	task->context = arch_init_user_thread(task_stack_top(task), task_start,
					     user_pc, user_sp);
	task_publish(task);
	arch_local_irq_restore(flags);
	return task;
}

int task_fork(const struct pt_regs *regs)
{
	unsigned long flags = arch_local_irq_save();
	struct task_struct *current = task_current();
	struct task_struct *child;
	int pid = -EAGAIN;

	if (next_pid > INT_MAX)
		goto out;
	pid = -ENOMEM;
	child = task_alloc();
	if (!child)
		goto out;
	u64 start = profile_begin(&child->usage.mm_dup);
	child->mm = mm_dup(current->mm);
	profile_end(start);
	if (!child->mm) {
		task_release_resources(child);
		kfree(child);
		goto out;
	}
	child->context = arch_init_fork_thread(task_stack_top(child), task_start, regs);
	vfs_fs_clone(&child->fs, &current->fs);
	fdtable_inherit(&child->files, &current->files);
	child->parent = current;
	child->pgid = current->pgid;
	memcpy(child->comm, current->comm, sizeof(child->comm));
	child->sig_ignore = current->sig_ignore;
	child->sig_blocked = current->sig_blocked;
	pid = next_pid++;
	child->pid = pid;
	task_publish(child);
out:
	arch_local_irq_restore(flags);
	return pid;
}

bool task_destroy(struct task_struct *task)
{
	unsigned long flags;

	if (!task || task == &boot_task)
		return false;
	flags = arch_local_irq_save();
	if (task->state != TASK_RUNNABLE) {
		arch_local_irq_restore(flags);
		return false;
	}
	list_del_init(&task->run_list);
	task_unpublish(task);
	task->state = TASK_DEAD;
	detach_children(task);
	if (task->parent) {
		struct task_struct *parent = task->parent;

		detach_child(task);
		wake_up_all(&parent->child_wait);
	}
	arch_local_irq_restore(flags);
	task_release_resources(task);
	kfree(task);
	return true;
}

static struct task_struct *task_find_any_by_pid_locked(int pid)
{
	struct task_struct *task;

	if (pid < 0)
		return NULL;
	list_for_each_entry(task, &all_tasks, task_node) {
		if (task->pid == pid)
			return task;
		if (task->pid > pid)
			break;
	}
	return NULL;
}

struct task_struct *task_find_by_pid_locked(int pid)
{
	struct task_struct *task;

	if (pid <= 0)
		return NULL;
	task = task_find_any_by_pid_locked(pid);
	return (task && task_is_user(task)) ? task : NULL;
}

bool task_get_info(int pid, struct task_info *out)
{
	unsigned long flags = arch_local_irq_save();
	const struct task_struct *task = task_find_any_by_pid_locked(pid);
	bool present = task && task->state != TASK_DEAD;

	if (present && out) {
		out->ppid = task->parent ? task->parent->pid : 0;
		out->pgid = task->pgid;
		out->state = task->state;
		memcpy(out->comm, task->comm, sizeof(out->comm));
	}
	arch_local_irq_restore(flags);
	return present;
}

bool task_for_each_vma(int pid,
		       bool (*visit)(uintptr_t start, uintptr_t end,
				     unsigned int flags, void *arg),
		       void *arg)
{
	unsigned long flags = arch_local_irq_save();
	const struct task_struct *task = task_find_any_by_pid_locked(pid);
	bool present = task && task->state != TASK_DEAD;

	if (present && visit && task->mm)
		mm_for_each_vma(task->mm, visit, arg);
	arch_local_irq_restore(flags);
	return present;
}

void task_for_each_pid(int first, bool (*visit)(int pid, void *arg), void *arg)
{
	unsigned long flags = arch_local_irq_save();
	const struct task_struct *task;

	list_for_each_entry(task, &all_tasks, task_node) {
		if (task->pid >= first && task->state != TASK_DEAD && !visit(task->pid, arg))
			break;
	}
	arch_local_irq_restore(flags);
}

bool task_pgid_exists_locked(int pgid)
{
	struct task_struct *task;

	if (pgid <= 0)
		return false;
	list_for_each_entry(task, &all_tasks, task_node) {
		if (task->pgid == pgid)
			return true;
	}
	return false;
}

bool task_pgid_exists(int pgid)
{
	unsigned long flags = arch_local_irq_save();
	bool exists = task_pgid_exists_locked(pgid);

	arch_local_irq_restore(flags);
	return exists;
}

int task_setpgid(int pid, int pgid)
{
	struct task_struct *current = task_current();
	struct task_struct *target;
	unsigned long flags;
	int err = 0;

	if (pid < 0 || pgid < 0)
		return -EINVAL;
	if (!current->mm)
		return -ESRCH;

	flags = arch_local_irq_save();
	if (!pid)
		pid = current->pid;
	if (!pgid)
		pgid = pid;
	target = task_find_by_pid_locked(pid);
	if (!target || (target != current && target->parent != current)) {
		err = -ESRCH;
		goto out;
	}
	if (target != current && target->did_exec) {
		err = -EACCES;
		goto out;
	}
	if (pgid != target->pid && !task_pgid_exists_locked(pgid)) {
		err = -EPERM;
		goto out;
	}
	if (target->pgid != pgid) {
		target->pgid = pgid;
		if (target->parent)
			wake_up_all(&target->parent->child_wait);
	}
out:
	arch_local_irq_restore(flags);
	return err;
}

int task_getpgid(int pid)
{
	struct task_struct *current = task_current();
	struct task_struct *target;
	unsigned long flags;
	int result;

	if (pid < 0)
		return -EINVAL;
	if (!current->mm)
		return -ESRCH;

	flags = arch_local_irq_save();
	if (!pid) {
		result = current->pgid;
	} else {
		target = task_find_by_pid_locked(pid);
		result = target ? target->pgid : -ESRCH;
	}
	arch_local_irq_restore(flags);
	return result;
}

struct child_wait {
	struct task_struct *parent;
	struct task_struct *zombie;
	int pid;
	long target_pgid;
	bool nohang;
	bool matched;
};

static bool child_matches_wait(const struct task_struct *child, const struct child_wait *wait)
{
	if (wait->pid > 0)
		return child->pid == wait->pid;
	if (wait->pid == -1)
		return true;
	return (long)child->pgid == wait->target_pgid;
}

static bool child_wait_ready(void *arg)
{
	struct child_wait *wait = arg;
	struct task_struct *child;

	wait->matched = false;
	list_for_each_entry(child, &wait->parent->children, sibling) {
		if (!child_matches_wait(child, wait))
			continue;
		wait->matched = true;
		if (child->state == TASK_ZOMBIE) {
			wait->zombie = child;
			return true;
		}
	}
	return !wait->matched || wait->nohang;
}

static void mm_usage_add(struct minux_mm_usage *dst, const struct minux_mm_usage *src)
{
	dst->elapsed_ns += src->elapsed_ns;
	dst->leaf_slots += src->leaf_slots;
	dst->present_visits += src->present_visits;
	dst->tables += src->tables;
	dst->refs += src->refs;
	dst->writable += src->writable;
}

static void task_usage_add(struct task_usage *dst, const struct task_usage *src)
{
	dst->utime_ns += src->utime_ns;
	dst->stime_ns += src->stime_ns;
	dst->min_flt += src->min_flt;
	dst->maj_flt += src->maj_flt;
	dst->nvcsw += src->nvcsw;
	dst->nivcsw += src->nivcsw;
	mm_usage_add(&dst->mm_dup, &src->mm_dup);
	mm_usage_add(&dst->mm_destroy, &src->mm_destroy);
}

static struct minux_timeval ns_to_timeval(u64 ns)
{
	u64 usec = ns / 1000;

	return (struct minux_timeval){
		.tv_sec = (long)(usec / 1000000),
		.tv_usec = (long)(usec % 1000000),
	};
}

static void fill_rusage(struct minux_rusage *ru, const struct task_usage *u)
{
	*ru = (struct minux_rusage){
		.ru_utime = ns_to_timeval(u->utime_ns),
		.ru_stime = ns_to_timeval(u->stime_ns),
		.ru_minflt = (long)u->min_flt,
		.ru_majflt = (long)u->maj_flt,
		.ru_nvcsw = (long)u->nvcsw,
		.ru_nivcsw = (long)u->nivcsw,
		.ru_mm_dup = u->mm_dup,
		.ru_mm_destroy = u->mm_destroy,
	};
}

void task_account_fault(const struct mm_struct *mm, bool major)
{
	struct task_struct *task = task_current();

	if (!task || !mm || task->mm != mm)
		return;
	if (major)
		task->usage.maj_flt++;
	else
		task->usage.min_flt++;
}

void task_account_tick(bool user_tick)
{
	struct task_struct *task = task_current();

	if (!task || task == &boot_task)
		return;
	if (user_tick)
		task->usage.utime_ns += TICK_NS;
	else
		task->usage.stime_ns += TICK_NS;
}

int task_getrusage(const struct task_struct *task, int who, struct minux_rusage *ru)
{
	struct task_usage snapshot;
	unsigned long flags;

	if (!task || !ru)
		return -EINVAL;

	flags = arch_local_irq_save();
	switch (who) {
	case RUSAGE_SELF:
		if (!task->mm) {
			snapshot = task->usage;
		} else {
			const struct task_struct *t;

			snapshot = (struct task_usage){ 0 };
			list_for_each_entry(t, &all_tasks, task_node) {
				if (t->mm == task->mm)
					task_usage_add(&snapshot, &t->usage);
			}
		}
		break;
	case RUSAGE_THREAD:
		snapshot = task->usage;
		break;
	case RUSAGE_CHILDREN:
		snapshot = task->child_usage;
		break;
	default:
		arch_local_irq_restore(flags);
		return -EINVAL;
	}
	arch_local_irq_restore(flags);

	fill_rusage(ru, &snapshot);
	return 0;
}

int task_wait_child(int pid, bool nohang, int *status, struct minux_rusage *ru)
{
	unsigned long flags = arch_local_irq_save();
	struct task_struct *parent = task_current();
	struct child_wait wait = {
		.parent = parent,
		.pid = pid,
		.target_pgid = pid == 0 ? parent->pgid : -(long)pid,
		.nohang = nohang,
	};
	int err, result;

	err = wait_event_interruptible(&parent->child_wait, child_wait_ready, &wait);
	if (err) {
		result = err;
	} else if (wait.zombie) {
		struct task_usage child = wait.zombie->usage;

		task_usage_add(&child, &wait.zombie->child_usage);
		task_usage_add(&parent->child_usage, &child);
		if (ru)
			fill_rusage(ru, &child);
		result = wait.zombie->pid;
		*status = wait.zombie->exit_status;
		task_unpublish(wait.zombie);
		detach_child(wait.zombie);
		kfree(wait.zombie);
	} else {
		result = wait.matched ? 0 : -ECHILD;
	}
	arch_local_irq_restore(flags);
	return result;
}
