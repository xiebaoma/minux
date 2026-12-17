#include "internal.h"

//loopback 是把包“发给自己”，把包原样塞回接收队列
static int loopback_xmit(struct net_device *dev, struct sk_buff *skb)
{
	return netif_rx(dev, skb);
}

static struct net_device loopback;

int loopback_init(void)
{
	loopback.name = "lo";
	loopback.type = NETDEV_LOOPBACK;
	loopback.xmit = loopback_xmit;
	return netdev_register(&loopback);
}
