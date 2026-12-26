#include <minux/errno.h>
#include <minux/irq.h>
#include <minux/selftest.h>
#include <minux/skbuff.h>
#include <minux/task.h>
#include <minux/timer.h>
#include "internal.h"

static struct wait_queue net_wait;
static bool work_pending;

void net_rx_init(void)
{
	init_wait_queue(&net_wait);
}

void net_rx_wake(void)
{
	unsigned long flags = arch_local_irq_save();

	work_pending = true;
	wake_up_all(&net_wait);
	arch_local_irq_restore(flags);
}

static bool work_ready(void *arg)
{
	(void)arg;
	return work_pending || net_rx_ready();
}

static void net_worker(void *arg)
{
	(void)arg;
	for (;;) {
		unsigned long flags = arch_local_irq_save();

		wait_event_interruptible_until(&net_wait, work_ready, NULL, arp_next_deadline());
		work_pending = false;
		arch_local_irq_restore(flags);
		arp_expire();
		for (unsigned int i = 0; i < NET_RX_QUEUE_LIMIT; i++) {
			struct sk_buff *skb = net_rx_dequeue();

			if (!skb)
				break;
			if (skb->dev->type == NETDEV_LOOPBACK)
				ipv4_input(skb);
			else if (skb->dev->type == NETDEV_ETHERNET)
				ethernet_input(skb);
			else
				kfree_skb(skb);
		}
	}
}

int net_start(void)
{
	struct net_device *lo = netdev_get_by_name("lo");
	struct net_device *eth = netdev_get_by_name("eth0");
	struct task_struct *worker;

	if (!lo)
		return -ENODEV;
	ipv4_init(lo, eth);
	worker = task_create(net_worker, NULL);
	if (!worker)
		return -ENOMEM;
	if (eth && eth->start) {
		int err = eth->start(eth);

		if (err) {
			task_destroy(worker);
			return err;
		}
	}
	return 0;
}

#ifdef CONFIG_SELFTEST
bool selftest_net_queues_empty(void)
{
	unsigned long flags = arch_local_irq_save();
	bool empty = !work_pending && !net_rx_ready() && arp_next_deadline() == TIMER_NO_DEADLINE;

	arch_local_irq_restore(flags);
	return empty;
}
#endif
