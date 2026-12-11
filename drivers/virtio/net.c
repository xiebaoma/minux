#include <minux/container_of.h>
#include <minux/errno.h>
#include <minux/io.h>
#include <minux/irq.h>
#include <minux/netdevice.h>
#include <minux/skbuff.h>
#include <minux/string.h>
#include <minux/virtio_net.h>
#include "mmio.h"

#define VIRTIO_NET_QUEUE_SIZE 16U
#define VIRTIO_NET_FREE_SLOTS ((1U << VIRTIO_NET_QUEUE_SIZE) - 1)
#define VIRTIO_NET_F_MAC (1U << 5)
#define ETH_HEADER_LEN 14U
#define ETH_MIN_FRAME_LEN 60U
#define ETH_FRAME_LEN 1514U

struct virtio_net_packet {
	/* 现代 virtio-net 的头部为 12 字节，仅协商 MAC 时 TX 全部填零。 */
	u8 header[12];
	u8 frame[ETH_FRAME_LEN];
};

struct virtio_net {
	struct net_device dev;
	struct virtio_mmio transport;
	struct virtqueue rx, tx;
	u32 tx_free;
	struct virtio_net_packet rx_buffers[VIRTIO_NET_QUEUE_SIZE];
	struct virtio_net_packet tx_buffers[VIRTIO_NET_QUEUE_SIZE];
};

/* 描述符和数据缓冲区常驻，即使设备失败也不会释放可能在途的 DMA 地址。 */
static struct virtio_net nic;

static int transmit(struct virtio_net *net, const struct sk_buff *skb)
{
	size_t len = skb_len(skb);
	u16 id = 0;
	struct virtio_net_packet *packet;

	if (len < ETH_HEADER_LEN || len > ETH_FRAME_LEN)
		return -EMSGSIZE;
	if (net->transport.failed)
		return -EIO;
	if (virtio_mmio_needs_reset(&net->transport))
		return virtio_mmio_fail(&net->transport, -EIO);
	if (!net->tx_free)
		return -EAGAIN;
	while (!(net->tx_free & (1U << id)))
		id++;
	net->tx_free &= ~(1U << id);
	packet = &net->tx_buffers[id];
	memcpy(packet->frame, skb->data, len);
	if (len < ETH_MIN_FRAME_LEN) {
		memset(packet->frame + len, 0, ETH_MIN_FRAME_LEN - len);
		len = ETH_MIN_FRAME_LEN;
	}
	net->tx.desc[id].length = cpu_to_le32(sizeof(packet->header) + len);
	virtq_add(&net->tx, id);
	virtio_mmio_notify(&net->transport, &net->tx);
	return 0;
}

//loopback 是把包“发给自己”，virtio_net 是把包“发给设备” 。
static int virtio_net_xmit(struct net_device *dev, struct sk_buff *skb)
{
	struct virtio_net *net = container_of(dev, struct virtio_net, dev);
	unsigned long flags = arch_local_irq_save();
	int err = transmit(net, skb);

	arch_local_irq_restore(flags);
	/* 设备持有独立的 TX 缓冲区，skb 在所有路径上均可立即释放。 */
	kfree_skb(skb);
	return err;
}

static int reclaim_tx(struct virtio_net *net)
{
	struct virtq_used used;
	int ret;

	while ((ret = virtq_pop(&net->tx, &used)) > 0) {
		u32 bit = 1U << used.id;

		if (net->tx_free & bit)
			return -EIO;
		net->tx_free |= bit;
	}
	return ret;
}

static void receive_frame(struct virtio_net *net, const struct virtq_used *used)
{
	const struct virtio_net_packet *packet = &net->rx_buffers[used->id];
	struct sk_buff *skb;
	size_t len;

	if (used->len < sizeof(packet->header) + ETH_HEADER_LEN || used->len > sizeof(*packet))
		return;
	len = used->len - sizeof(packet->header);
	skb = alloc_skb(len, 0);
	if (!skb)
		return;
	memcpy(skb_put(skb, len), packet->frame, len);
	netif_rx(&net->dev, skb);
}

//收帧 + 归还 buffer
static int drain_rx(struct virtio_net *net)
{
	struct virtq_used used;
	u32 recycled = 0;
	int ret;

	/* 先读完已完成的槽，再归还 DMA 区。一轮最多处理一整条队列。 */
	while ((ret = virtq_pop(&net->rx, &used)) > 0) {
		u32 bit = 1U << used.id;

		if (recycled & bit)
			return -EIO;
		recycled |= bit;
		receive_frame(net, &used);
	}
	if (ret || !recycled)
		return ret;
	for (u16 id = 0; id < net->rx.size; id++)
		if (recycled & (1U << id))
			virtq_add(&net->rx, id);
	virtio_mmio_notify(&net->transport, &net->rx);
	return 0;
}

void virtio_net_handle_interrupt(void)
{
	struct virtio_mmio *transport = &nic.transport;
	u32 pending = virtio_mmio_ack_irq(transport);
	int err = 0;

	/* 先确认本次中断，再读完成队列。随后到达的完成项可以再次触发 IRQ。 */
	if (transport->failed)
		return;
	if (virtio_mmio_needs_reset(transport)) {
		err = -EIO;
	} else if (pending & VIRTIO_IRQ_USED) {
		err = reclaim_tx(&nic);
		if (!err)
			err = drain_rx(&nic);
	}
	if (err)
		virtio_mmio_fail(transport, err);
}

//探测并初始化网卡
int virtio_net_probe(uintptr_t regs, size_t size, u32 clock_hz, struct net_device **out)
{
	struct virtio_net *net = &nic;
	struct virtio_mmio *transport = &net->transport;
	int err = virtio_mmio_match(regs, size, 1);

	if (err)
		return err;
	if (transport->regs)
		return -EBUSY;
	transport->regs = regs;
	transport->timeout_ticks = 2ULL * clock_hz;
	err = virtio_mmio_negotiate(transport, VIRTIO_NET_F_MAC);
	if (err)
		return err;
	if (!(transport->features & VIRTIO_NET_F_MAC))
		return virtio_mmio_fail(transport, -ENOTSUP);
	err = virtio_mmio_config_bytes(transport, 0, net->dev.mac, sizeof(net->dev.mac));
	if (err)
		return err;
	err = virtio_mmio_init_queue(transport, &net->rx, 0, VIRTIO_NET_QUEUE_SIZE, true);
	if (err)
		return err;
	err = virtio_mmio_init_queue(transport, &net->tx, 1, VIRTIO_NET_QUEUE_SIZE, true);
	if (err)
		return err;
	for (u16 id = 0; id < VIRTIO_NET_QUEUE_SIZE; id++) {
		if (!virtq_set_desc(&net->rx, id, &net->rx_buffers[id], sizeof(net->rx_buffers[id]), VQ_WRITE, 0) ||
		    !virtq_set_desc(&net->tx, id, &net->tx_buffers[id], sizeof(net->tx_buffers[id]), 0, 0))
			return virtio_mmio_fail(transport, -EIO);
		virtq_add(&net->rx, id);
	}
	net->dev.name = "eth0";
	net->dev.type = NETDEV_ETHERNET;
	net->dev.xmit = virtio_net_xmit;
	net->tx_free = VIRTIO_NET_FREE_SLOTS;
	err = netdev_register(&net->dev);
	if (err)
		return virtio_mmio_fail(transport, err);
	virtio_mmio_ready(transport);
	virtio_mmio_notify(transport, &net->rx);
	*out = &net->dev;
	return 0;
}

#ifdef CONFIG_SELFTEST
bool virtio_net_tx_idle(void)
{
	unsigned long flags = arch_local_irq_save();
	bool idle = !nic.transport.failed && nic.tx_free == VIRTIO_NET_FREE_SLOTS;

	arch_local_irq_restore(flags);
	return idle;
}
#endif
