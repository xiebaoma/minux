#include <minux/buddy.h>
#include <minux/irq.h>
#include <minux/netdevice.h>
#include <minux/skbuff.h>
#include <minux/slab.h>
#include <minux/string.h>
#include <minux/timer.h>
#include <minux/virtio_net.h>
#include "test.h"

/* 与 test_uart_irq.py 的宿主机以太网帧交换配对。 */
#define TEST_FRAMES 64U

static struct sk_buff *wait_for_frame(u64 deadline)
{
	struct sk_buff *skb;

	while (!(skb = net_rx_dequeue()) && monotonic_time_ns() < deadline)
		arch_wait_for_interrupt();
	return skb;
}

void test_virtio_net(void)
{
	static const u8 mac[] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
	struct net_device *dev = netdev_get_by_name("eth0");
	u64 pages_before = buddy_free_pages();
	size_t slab_before = slab_allocated_objects();
	u64 deadline = monotonic_time_ns() + 5 * NSEC_PER_SEC;
	unsigned int seq;
	struct sk_buff *skb;

	check(dev && !memcmp(dev->mac, mac, sizeof(mac)), "virtio-net: register eth0 with device MAC");
	if (!dev)
		return;
	test_puts("virtio-net test: ready\n");
	for (seq = 0; seq < TEST_FRAMES; seq++) {
		skb = wait_for_frame(deadline);
		if (!skb)
			break;
		if (skb->dev != dev || skb_len(skb) != (seq % 2 ? 1514U : 60U) ||
		    memcmp(skb->data, mac, sizeof(mac)) || skb->data[12] != 0x88 || skb->data[13] != 0xb5) {
			kfree_skb(skb);
			break;
		}
		/* 回送收到的帧，交换源与目的地址。宿主机核对全部字节。 */
		memcpy(skb->data, skb->data + sizeof(mac), sizeof(mac));
		memcpy(skb->data + sizeof(mac), mac, sizeof(mac));
		if (netdev_xmit(dev, skb))
			break;
	}
	check(seq == TEST_FRAMES, "virtio-net: RX and TX wrap the split rings repeatedly");
	while (!virtio_net_tx_idle() && monotonic_time_ns() < deadline)
		arch_wait_for_interrupt();
	check(virtio_net_tx_idle(), "virtio-net: TX interrupts reclaimed every descriptor");
	skb = net_rx_dequeue();
	check(!skb, "virtio-net: receive queue drained");
	kfree_skb(skb);
	check(buddy_free_pages() == pages_before && slab_allocated_objects() == slab_before,
	      "virtio-net: packet processing releases pages and slab objects");
}
