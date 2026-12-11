#include <minux/errno.h>
#include <minux/skbuff.h>
#include <minux/string.h>
#include "internal.h"

static const u8 broadcast[ETH_ADDR_LEN] = { 255, 255, 255, 255, 255, 255 };
static const u8 zero_mac[ETH_ADDR_LEN];

int ethernet_output(struct net_device *dev, struct sk_buff *skb, const u8 *dst, u16 type)
{
	u8 *eth = skb_push(skb, ETH_HEADER_LEN);

	if (!eth) {
		kfree_skb(skb);
		return -EINVAL;
	}
	memcpy(eth, dst ? dst : broadcast, ETH_ADDR_LEN);
	memcpy(eth + ETH_ADDR_LEN, dev->mac, ETH_ADDR_LEN);
	net_put_be16(eth + 12, type);
	return netdev_xmit(dev, skb);
}

void ethernet_input(struct sk_buff *skb)
{
	const u8 *eth = skb->data;
	const u8 *src;
	u16 type;
	bool unicast;

	if (skb_len(skb) < ETH_HEADER_LEN)
		goto drop;
	src = eth + ETH_ADDR_LEN;
	if ((src[0] & 1) || !memcmp(src, zero_mac, ETH_ADDR_LEN))
		goto drop;
	type = net_get_be16(eth + 12);
	unicast = !memcmp(eth, skb->dev->mac, ETH_ADDR_LEN);
	skb_pull(skb, ETH_HEADER_LEN);
	if (type == ETH_P_IP && unicast)
		ipv4_input(skb);
	else if (type == ETH_P_ARP && (unicast || !memcmp(eth, broadcast, ETH_ADDR_LEN)))
		arp_input(skb, src);
	else
		goto drop;
	return;

drop:
	kfree_skb(skb);
}
