#include <minux/buddy.h>
#include <minux/errno.h>
#include <minux/irq.h>
#include <minux/signal.h>
#include <minux/slab.h>
#include <minux/syscall.h>
#include <minux/task.h>
#include <uapi/minux/socket.h>
#include "test.h"

struct udp_interrupt {
	struct task_struct *reader;
	bool sleeping, done;
	long result;
};

static void blocked_receive(void *arg)
{
	struct udp_interrupt *probe = arg;
	long fd = sys_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);

	probe->result = fd;
	if (fd >= 0) {
		probe->result = sys_recvfrom(fd, 0, 0, 0, 0, 0);
		sys_close(fd);
	}
	probe->done = true;
}

static void interrupt_receive(void *arg)
{
	struct udp_interrupt *probe = arg;
	unsigned long irq = arch_local_irq_save();

	/* 确保读取线程已进入等待，允许它在 recvfrom 之前被抢占。 */
	while (!probe->done && probe->reader->state == TASK_RUNNABLE)
		schedule();
	if (!probe->done) {
		probe->sleeping = probe->reader->state == TASK_INTERRUPTIBLE;
		probe->reader->sig_pending |= 1ULL << (SIGINT - 1);
		task_wake_interruptible(probe->reader);
	}
	arch_local_irq_restore(irq);
}

void test_udp_interrupt(void)
{
	struct udp_interrupt probe = { 0 };
	u64 pages = buddy_free_pages();
	size_t objects = slab_allocated_objects();
	unsigned long irq = arch_local_irq_save();
	struct task_struct *sender;

	probe.reader = task_create(blocked_receive, &probe);
	sender = task_create(interrupt_receive, &probe);
	check(probe.reader && sender, "UDP: create a blocked reader and signal sender");
	if (!probe.reader || !sender) {
		task_destroy(probe.reader);
		task_destroy(sender);
		arch_local_irq_restore(irq);
		return;
	}
	arch_local_irq_restore(irq);
	while (!probe.done)
		task_idle_once();
	check(probe.sleeping && probe.result == -EINTR, "UDP: signal interrupts recvfrom with EINTR");
	check(buddy_free_pages() == pages && slab_allocated_objects() == objects,
	      "UDP: reclaim an interrupted socket and both tasks");
}
