#include <minux/errno.h>
#include <minux/netdevice.h>
#include <minux/skbuff.h>
#include <minux/spinlock.h>
#include <minux/string.h>
#include "internal.h"

static struct list_head devices;
static struct list_head rx_queue;
static struct spinlock net_lock = SPINLOCK_INIT;
static unsigned int rx_queued;

int net_init(void)
{
	/* 在启动时填充地址字段，兼容由固件直接加载的 PIE 内核。 */
	INIT_LIST_HEAD(&devices);
	INIT_LIST_HEAD(&rx_queue);
	net_rx_init();
	icmp_init();
	udp_init();
	net_socket_init();
	return loopback_init();
}

static struct net_device *find_device(const char *name)
{
	struct list_head *node;

	list_for_each(node, &devices) {
		struct net_device *dev = list_entry(node, struct net_device, node);

		if (!strcmp(dev->name, name))
			return dev;
	}
	return NULL;
}

int netdev_register(struct net_device *dev)
{
	unsigned long flags;
	int err = 0;

	if (!dev || !dev->name || !dev->name[0] || !dev->xmit)
		return -EINVAL;
	flags = spin_lock_irqsave(&net_lock);
	if (find_device(dev->name))
		err = -EEXIST;
	else
		list_add_tail(&dev->node, &devices);
	spin_unlock_irqrestore(&net_lock, flags);
	return err;
}

struct net_device *netdev_get_by_name(const char *name)
{
	unsigned long flags = spin_lock_irqsave(&net_lock);
	struct net_device *dev = find_device(name);

	spin_unlock_irqrestore(&net_lock, flags);
	return dev;
}

int netdev_xmit(struct net_device *dev, struct sk_buff *skb)
{
	if (!dev) {
		kfree_skb(skb);
		return -ENODEV;
	}
	return dev->xmit(dev, skb);
}

int netif_rx(struct net_device *dev, struct sk_buff *skb)
{
	unsigned long flags;
	int err = 0;

	if (!dev) {
		kfree_skb(skb);
		return -ENODEV;
	}

	flags = spin_lock_irqsave(&net_lock);
	if (rx_queued == NET_RX_QUEUE_LIMIT) {
		err = -ENOSPC;
	} else {
		skb->dev = dev;
		list_add_tail(&skb->queue_node, &rx_queue);
		rx_queued++;
	}
	spin_unlock_irqrestore(&net_lock, flags);
	if (err)
		kfree_skb(skb);
	else
		net_rx_wake();
	return err;
}

struct sk_buff *net_rx_dequeue(void)
{
	struct sk_buff *skb = NULL;
	unsigned long flags = spin_lock_irqsave(&net_lock);

	if (!list_empty(&rx_queue)) {
		skb = list_first_entry(&rx_queue, struct sk_buff, queue_node);
		list_del_init(&skb->queue_node);
		rx_queued--;
	}
	spin_unlock_irqrestore(&net_lock, flags);
	return skb;
}

bool net_rx_ready(void)
{
	unsigned long flags = spin_lock_irqsave(&net_lock);
	bool ready = !list_empty(&rx_queue);

	spin_unlock_irqrestore(&net_lock, flags);
	return ready;
}
