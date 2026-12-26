#include <minux/errno.h>
#include <minux/igc.h>
#include <minux/netdevice.h>
#include <minux/printk.h>
#include <minux/skbuff.h>

static struct net_device eth0;

static int igc_xmit(struct net_device *dev, struct sk_buff *skb)
{
	int err = igc_tx_submit(skb->data, skb_len(skb));

	(void)dev;
	/* 提交成功时帧已复制到 DMA 缓冲区，失败时也由这里消费 skb。 */
	kfree_skb(skb);
	return err;
}

void igc_net_register(void)
{
	int err;

	/* 控制器就绪即可注册，链路协商可能要等到插线后才完成。 */
	if (igc_get_mac(eth0.mac))
		return;
	eth0.name = "eth0";
	eth0.type = NETDEV_ETHERNET;
	eth0.xmit = igc_xmit;

	err = netdev_register(&eth0);
	if (err) {
		pr_warn("igc: cannot register eth0: %d\n", err);
		return;
	}
	pr_info("igc: eth0 MAC=%02x:%02x:%02x:%02x:%02x:%02x\n",
		eth0.mac[0], eth0.mac[1], eth0.mac[2], eth0.mac[3], eth0.mac[4], eth0.mac[5]);
}

int igc_net_poll_rx(void)
{
	/* 空轮询复用同一个空包，只有收到完整帧才交出所有权。 */
	static struct sk_buff *spare;
	struct sk_buff *skb = spare;
	ssize_t len;
	int err;

	if (!skb) {
		skb = alloc_skb(IGC_MAX_FRAME_LEN, 0);
		if (!skb)
			return -ENOMEM;
	}
	len = igc_poll_rx(skb->data, skb_tailroom(skb));
	if (!len) {
		spare = skb;
		return 0;
	}
	spare = NULL;
	if (len < 0) {
		kfree_skb(skb);
		return (int)len;
	}
	skb_put(skb, len);
	err = netif_rx(&eth0, skb);
	return err ? err : 1;
}
