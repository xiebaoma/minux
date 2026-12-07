#include <minux/buddy.h>
#include <minux/errno.h>
#include <minux/limits.h>
#include <minux/netdevice.h>
#include <minux/skbuff.h>
#include <minux/slab.h>
#include <minux/string.h>
#include "test.h"

void test_skbuff(void)
{
	static const u8 header[8] = { 0, 1, 2, 3, 252, 253, 254, 255 };
	static const u8 payload[24] = { 17, 32, 0, 233, 175, 16, 89, 0, 42 };
	struct sk_buff *skb;
	u8 *data, *head;

	skb = alloc_skb(7, 8);
	check(!skb, "sk_buff: reject headroom larger than capacity");
	kfree_skb(skb);
	skb = alloc_skb(SIZE_MAX, 0);
	check(!skb, "sk_buff: reject allocation size overflow");
	kfree_skb(skb);

	skb = alloc_skb(0, 0);
	check(skb && !skb_len(skb) && !skb_headroom(skb) && !skb_tailroom(skb) &&
	      !skb_put(skb, 1) && !skb_push(skb, 1), "sk_buff: zero-capacity buffer");
	kfree_skb(skb);

	skb = alloc_skb(sizeof(header) + sizeof(payload), sizeof(header));
	check(skb && !skb_len(skb) && skb_headroom(skb) == sizeof(header) &&
	      skb_tailroom(skb) == sizeof(payload), "sk_buff: reserve headroom and tailroom");
	if (!skb)
		return;
	data = skb_put(skb, sizeof(payload));
	head = skb_push(skb, sizeof(header));
	check(data && head && skb_len(skb) == sizeof(header) + sizeof(payload) &&
	      !skb_headroom(skb) && !skb_tailroom(skb), "sk_buff: use exact head and tail room");
	if (data && head) {
		memcpy(head, header, sizeof(header));
		memcpy(data, payload, sizeof(payload));
		check(!skb_push(skb, 1) && !skb_put(skb, 1) &&
		      !skb_pull(skb, skb_len(skb) + 1) && !skb_trim(skb, skb_len(skb) + 1) &&
		      skb->data == head && skb->tail == data + sizeof(payload) &&
		      !memcmp(head, header, sizeof(header)) && !memcmp(data, payload, sizeof(payload)),
		      "sk_buff: reject overrun without changing bounds or bytes");
		check(skb_pull(skb, sizeof(header)) == data && skb_headroom(skb) == sizeof(header) &&
		      skb_len(skb) == sizeof(payload), "sk_buff: remove a header");
		check(skb_trim(skb, 9) && skb_len(skb) == 9 && skb_tailroom(skb) == sizeof(payload) - 9 &&
		      !memcmp(skb->data, payload, 9), "sk_buff: trim to a shorter payload");
		check(skb_pull(skb, 9) == skb->tail && !skb_len(skb), "sk_buff: pull the full payload");
	}
	kfree_skb(skb);
}

static size_t packet_len(unsigned int seq)
{
	return seq % 2 ? 1500 : 37;
}

static unsigned int fill_loopback(struct net_device *lo)
{
	unsigned int seq;

	for (seq = 0; seq < NET_RX_QUEUE_LIMIT; seq++) {
		size_t len = packet_len(seq);
		struct sk_buff *skb = alloc_skb(len + 16, 16);
		u8 *data;

		if (!skb)
			break;
		data = skb_put(skb, len);
		if (!data) {
			kfree_skb(skb);
			break;
		}
		for (size_t i = 0; i < len; i++)
			data[i] = (u8)(seq + i);
		if (netdev_xmit(lo, skb))
			break;
	}
	return seq;
}

static bool check_loopback_packet(struct net_device *lo, const struct sk_buff *skb,
				  unsigned int seq)
{
	size_t len = packet_len(seq);

	if (skb->dev != lo || skb_len(skb) != len || skb_headroom(skb) != 16)
		return false;
	for (size_t i = 0; i < len; i++)
		if (skb->data[i] != (u8)(seq + i))
			return false;
	return true;
}

void test_loopback(void)
{
	struct net_device *lo = netdev_get_by_name("lo");
	u64 pages_before = buddy_free_pages();
	size_t slab_before = slab_allocated_objects();
	struct sk_buff *skb;

	check(lo != NULL, "loopback: lo is registered at boot");
	if (!lo)
		return;
	check(!netdev_get_by_name("unused") && netdev_register(lo) == -EEXIST,
	      "loopback: find devices by unique name");

	for (unsigned int round = 0; round < 3; round++) {
		unsigned int sent = fill_loopback(lo);
		unsigned int received = 0;
		bool match = true;

		check(sent == NET_RX_QUEUE_LIMIT, "loopback: fill receive queue through xmit");
		skb = alloc_skb(128, 16);
		check(skb && netdev_xmit(lo, skb) == -ENOSPC, "loopback: drop packet when queue is full");
		while ((skb = net_rx_dequeue())) {
			if (!check_loopback_packet(lo, skb, received))
				match = false;
			received++;
			kfree_skb(skb);
		}
		check(match && received == sent, "loopback: receive exact bytes in FIFO order");
		check(buddy_free_pages() == pages_before && slab_allocated_objects() == slab_before,
		      "loopback: drain and drop paths release buddy pages and slab objects");
	}
	skb = alloc_skb(32, 0);
	check(skb && netdev_xmit(NULL, skb) == -ENODEV, "loopback: drop on missing transmit device");
	skb = alloc_skb(1500, 0);
	check(skb && netif_rx(NULL, skb) == -ENODEV, "loopback: drop on missing receive device");
	skb = net_rx_dequeue();
	check(!skb, "loopback: dropped packets stay out of the receive queue");
	kfree_skb(skb);
	check(buddy_free_pages() == pages_before && slab_allocated_objects() == slab_before,
	      "loopback: invalid device paths release both allocation sizes");
}
