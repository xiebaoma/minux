#include <minux/buddy.h>
#include <minux/bug.h>
#ifdef CONFIG_USER_TASKS
#include <minux/console.h>
#include <minux/errno.h>
#include <minux/procfs.h>
#include <minux/signal.h>
#endif
#include <minux/irq.h>
#include <minux/limits.h>
#ifdef CONFIG_USER_MODE
#include <minux/mm.h>
#endif
#include <minux/page.h>
#include <minux/slab.h>
#include <minux/string.h>
#include <minux/switch_to.h>
#include <minux/task.h>
#include <minux/wait.h>
#include "task_internal.h"

struct list_head all_tasks;
static unsigned int next_pid = 1;

#ifdef CONFIG_USER_MODE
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
#endif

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

static void task_release_resources(struct task_struct *task)
{
#ifdef CONFIG_USER_TASKS
	tty_task_exit(task);
#endif
#ifdef CONFIG_USER_MODE
	fdtable_release(&task->files);
	vfs_fs_release(&task->fs);
	mm_destroy(task->mm);
#endif
	BUG_ON(!free_pages(task->stack_page, TASK_STACK_ORDER));
	task->mm = NULL;
	task->stack_page = NULL;
	task->context = NULL;
}

static void task_unpublish(struct task_struct *task)
{
	if (!list_empty(&task->task_node)) {
		list_del_init(&task->task_node);
#ifdef CONFIG_USER_MODE
		if (task_is_user(task)) {
			BUG_ON(!user_task_count);
			user_task_count--;
		}
#endif
	}
#ifdef CONFIG_USER_TASKS
	if (task->pid > 0)
		procfs_forget_pid(task->pid);
#endif
}

#ifdef CONFIG_USER_TASKS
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
#endif

void task_reap_dead(struct task_struct *task)
{
#ifdef CONFIG_USER_MODE
	bool is_user = task_is_user(task);
	int pid = task->pid;
	int status = task->exit_status;
#endif
#ifdef CONFIG_USER_TASKS
	detach_children(task);
#endif
	task_release_resources(task);
#ifdef CONFIG_USER_TASKS
	if (task->parent) {
		task->state = TASK_ZOMBIE;
		wake_up_all(&task->parent->child_wait);
		return;
	}
#endif
	task_unpublish(task);
	kfree(task);
#ifdef CONFIG_USER_MODE
	if (is_user && user_exit_observer)
		user_exit_observer(pid, status, user_exit_observer_arg);
#endif
}

void task_exit_current(int status)
{
	struct task_struct *current;

	arch_local_irq_save();
	current = task_current();
	BUG_ON(current == &boot_task || current->state != TASK_RUNNING);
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
#ifdef CONFIG_USER_MODE
	if (task->mm) {
#ifdef CONFIG_USER_TASKS
		signal_deliver_pending();
#endif
		arch_enter_user(task_stack_top(task));
	}
#endif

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
#ifdef CONFIG_USER_MODE
	if (task_is_user(task))
		user_task_count++;
#endif
#ifdef CONFIG_USER_TASKS
	if (task->parent)
		list_add_tail(&task->sibling, &task->parent->children);
#endif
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

#ifdef CONFIG_USER_MODE
struct task_struct *task_create_user(struct mm_struct *mm, uintptr_t user_pc,
				     uintptr_t user_sp)
{
	struct task_struct *task;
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
#ifdef CONFIG_USER_TASKS
	struct task_struct *current = task_current();

	if (current->mm) {
		task->parent = current;
		task->pgid = current->pgid;
		vfs_fs_clone(&task->fs, &current->fs);
	} else {
		vfs_fs_init_root(&task->fs);
	}
#else
	vfs_fs_init_root(&task->fs);
#endif
	task->context = arch_init_user_thread(task_stack_top(task), task_start,
					     user_pc, user_sp);
	task_publish(task);
	arch_local_irq_restore(flags);
	return task;
}
#endif

#ifdef CONFIG_USER_TASKS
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
	child->mm = mm_dup(current->mm);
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
#endif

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
#ifdef CONFIG_USER_TASKS
	detach_children(task);
	if (task->parent) {
		struct task_struct *parent = task->parent;

		detach_child(task);
		wake_up_all(&parent->child_wait);
	}
#endif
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

#ifdef CONFIG_USER_TASKS
struct task_struct *task_find_by_pid_locked(int pid)
{
	struct task_struct *task;

	if (pid <= 0)
		return NULL;
	task = task_find_any_by_pid_locked(pid);
	return (task && task_is_user(task)) ? task : NULL;
}
#endif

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

#ifdef CONFIG_USER_TASKS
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

int task_wait_child(int pid, bool nohang, int *status)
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
#endif
