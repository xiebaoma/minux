#include <minux/netdevice.h>

//loopback 是把包“发给自己”，virtio_net 是把包“发给设备” 。
static int loopback_xmit(struct net_device *dev, struct sk_buff *skb)
{
	return netif_rx(dev, skb);
}

static struct net_device loopback = {
	.name = "lo",
	.xmit = loopback_xmit,
};

int loopback_init(void)
{
	return netdev_register(&loopback);
}
