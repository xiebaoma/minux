#include <minux/errno.h>
#include <minux/fs.h>
#include <minux/irq.h>
#include <minux/poll.h>
#include <minux/signal.h>
#include <minux/slab.h>
#include <minux/stddef.h>
#include <minux/syscall.h>
#include <minux/task.h>
#include <minux/time.h>
#include <minux/timer.h>
#include <minux/uaccess.h>
#include <minux/wait.h>

_Static_assert(sizeof(struct pollfd) == 8 && offsetof(struct pollfd, revents) == 6,
	       "pollfd ABI layout");

struct poll_waiter {
	struct wait_queue_entry wait;
	struct wait_queue *queue;
	struct poll_waiter *next;
};

struct poll_table {
	struct poll_waiter *waiters;
	int error;
};

void poll_wait(struct poll_table *table, struct wait_queue *queue)
{
	struct poll_waiter *waiter;

	if (!table || table->error)
		return;
	for (waiter = table->waiters; waiter; waiter = waiter->next) {
		if (waiter->queue == queue)
			return;
	}
	waiter = kmalloc(sizeof(*waiter));
	if (!waiter) {
		table->error = -ENOMEM;
		return;
	}
	waiter->queue = queue;
	waiter->wait.task = task_current();
	waiter->next = table->waiters;
	list_add_tail(&waiter->wait.node, &queue->entries);
	table->waiters = waiter;
}

#ifdef CONFIG_USER_TASKS
struct poll_request {
	struct pollfd *fds;
	size_t count;
	int ready;
};

static void poll_free_waiters(struct poll_table *table)
{
	while (table->waiters) {
		struct poll_waiter *waiter = table->waiters;

		table->waiters = waiter->next;
		list_del(&waiter->wait.node);
		kfree(waiter);
	}
}

static unsigned int poll_fd(const struct pollfd *fd, struct poll_table *table)
{
	struct file *file;
	unsigned int events = POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM;

	if (fd->fd < 0)
		return 0;
	/* 任务独占自己的 fd 表，等待期间槽位继续持有文件引用。 */
	file = fd_get_file(fd->fd);
	if (!file)
		return POLLNVAL;
	if (file->stream && file->stream->poll)
		events = file->stream->poll(file, table);
	return events & ((unsigned short)fd->events | POLLERR | POLLHUP | POLLNVAL);
}

static void poll_scan(struct poll_request *request, struct poll_table *table)
{
	request->ready = 0;
	for (size_t i = 0; i < request->count; i++) {
		struct pollfd *fd = &request->fds[i];

		fd->revents = poll_fd(fd, table);
		request->ready += fd->revents != 0;
	}
}

static bool poll_ready(void *arg)
{
	struct poll_request *request = arg;

	poll_scan(request, NULL);
	return request->ready != 0;
}

/* 注册、复查和入睡均在同一关中断区间。 */
static int poll_files(struct poll_request *request, u64 deadline)
{
	struct poll_table table = { 0 };
	int err;

	if (poll_ready(request))
		return request->ready;
	if (signal_has_pending(task_current()))
		return -EINTR;
	if (!deadline)
		return 0;

	poll_scan(request, &table);
	err = table.error;
	if (!request->ready && !err)
		err = wait_event_interruptible_until(NULL, poll_ready, request, deadline);
	/* 与唤醒同时到达的就绪事件优先于信号。 */
	if (err == -EINTR)
		poll_scan(request, NULL);
	poll_free_waiters(&table);
	if (err == -ETIMEDOUT)
		err = 0;
	return request->ready ? request->ready : err;
}

long sys_ppoll(uintptr_t ufds, size_t nfds, uintptr_t utimeout,
	       uintptr_t umask, size_t sigsetsize)
{
	struct pollfd fds[FD_MAX];
	struct poll_request request = { .fds = fds, .count = nfds };
	struct minux_timespec timeout;
	u64 start = 0, deadline = TIMER_NO_DEADLINE;
	minux_sigset_t sigmask;
	unsigned long irq;
	int result;

	if (nfds > FD_MAX)
		return -EINVAL;
	if (utimeout) {
		if (copy_from_user(&timeout, utimeout, sizeof(timeout)))
			return -EFAULT;
		result = time_make_deadline(&timeout, &start, &deadline);
		if (result)
			return result;
	}
	if (umask) {
		if (sigsetsize != sizeof(sigmask))
			return -EINVAL;
		if (copy_from_user(&sigmask, umask, sizeof(sigmask)))
			return -EFAULT;
	}
	if (nfds && copy_from_user(fds, ufds, nfds * sizeof(*fds)))
		return -EFAULT;

	irq = arch_local_irq_save();
	if (umask)
		signal_set_wait_mask(sigmask);
	result = poll_files(&request, deadline);
	if (umask && result != -EINTR)
		signal_restore_wait_mask();
	arch_local_irq_restore(irq);

	if (result >= 0) {
		for (size_t i = 0; i < nfds; i++) {
			uintptr_t revents = ufds + i * sizeof(*fds) + offsetof(struct pollfd, revents);

			if (copy_to_user_exact(revents, &fds[i].revents, sizeof(fds[i].revents))) {
				result = -EFAULT;
				break;
			}
		}
	}
	if (utimeout && deadline) {
		struct minux_timespec remaining = time_remaining(&timeout, start);

		/* RV64 原始调用尝试写回剩余时间，libc 传入调用者超时值的副本。 */
		copy_to_user_exact(utimeout, &remaining, sizeof(remaining));
	}
	return result;
}
#endif
