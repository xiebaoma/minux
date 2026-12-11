#include <minux/errno.h>
#include <minux/irq.h>
#include <minux/skbuff.h>
#include <minux/string.h>
#include <minux/timer.h>
#include <minux/wait.h>
#include "internal.h"

#define ARP_LEN 28U
#define ARP_REQUEST 1U
#define ARP_REPLY 2U
#define ARP_CACHE_SIZE 8U
#define ARP_QUEUE_LIMIT 4U
#define ARP_TIMEOUT_NS NSEC_PER_SEC
#define ARP_TTL_NS (60 * NSEC_PER_SEC)

enum arp_state { ARP_EMPTY, ARP_PENDING, ARP_REACHABLE, ARP_FAILED };

struct arp_entry {
	struct net_device *dev;
	u32 peer;
	enum arp_state state;
	u64 expires;
	u8 mac[ETH_ADDR_LEN];
	struct list_head packets;		//目的 MAC 还没解析出来时，暂时发不出去的 skb 就挂在这里等
	struct wait_queue wait;
	unsigned int queued, waiters;
	int result;
};

/* 单 hart：关本地中断保护状态变更，等待期间由 waiters 固定槽位。 */
static struct arp_entry cache[ARP_CACHE_SIZE];

static struct arp_entry *find_entry(struct net_device *dev, u32 peer)
{
	for (size_t i = 0; i < ARP_CACHE_SIZE; i++)
		if (cache[i].state != ARP_EMPTY && cache[i].dev == dev && cache[i].peer == peer)
			return &cache[i];
	return NULL;
}

static struct arp_entry *new_entry(struct net_device *dev, u32 peer)
{
	struct arp_entry *oldest = NULL;

	for (size_t i = 0; i < ARP_CACHE_SIZE; i++) {
		struct arp_entry *entry = &cache[i];

		if (entry->state != ARP_PENDING && !entry->waiters &&
		    (!oldest || entry->expires < oldest->expires))
			oldest = entry;
	}
	if (oldest) {
		oldest->dev = dev;
		oldest->peer = peer;
		INIT_LIST_HEAD(&oldest->packets);
		init_wait_queue(&oldest->wait);
	}
	return oldest;
}

static int send_arp(struct net_device *dev, u16 op, u32 peer, const u8 *mac)
{
	struct sk_buff *skb = alloc_skb(ETH_HEADER_LEN + ARP_LEN, ETH_HEADER_LEN);
	u8 *arp;

	if (!skb)
		return -ENOMEM;
	arp = skb_put(skb, ARP_LEN);
	memset(arp, 0, ARP_LEN);
	net_put_be16(arp, 1); /* Ethernet */
	net_put_be16(arp + 2, ETH_P_IP);
	arp[4] = ETH_ADDR_LEN;
	arp[5] = 4;
	net_put_be16(arp + 6, op);
	memcpy(arp + 8, dev->mac, ETH_ADDR_LEN);
	net_put_be32(arp + 14, dev->ipv4.addr);
	if (mac)
		memcpy(arp + 18, mac, ETH_ADDR_LEN);
	net_put_be32(arp + 24, peer);
	return ethernet_output(dev, skb, mac, ETH_P_ARP);
}

static void complete(struct arp_entry *entry, const u8 *mac, int error, u64 now)
{
	entry->state = error ? ARP_FAILED : ARP_REACHABLE;
	entry->expires = error ? 0 : now + ARP_TTL_NS;
	entry->result = error;
	if (!error)
		memcpy(entry->mac, mac, ETH_ADDR_LEN);
	while (!list_empty(&entry->packets)) {
		struct sk_buff *skb = list_first_entry(&entry->packets, struct sk_buff, queue_node);

		list_del_init(&skb->queue_node);
		if (error)
			kfree_skb(skb);
		else
			ethernet_output(entry->dev, skb, entry->mac, ETH_P_IP);
	}
	entry->queued = 0;
	wake_up_all(&entry->wait);
}

static bool resolved(void *arg)
{
	const struct arp_entry *entry = arg;
	return entry->state != ARP_PENDING;
}

//调用者给它一个“只差以太网头的 IP 包 + 下一跳 IP”，它负责把这个包 送达 ：
//有 MAC 就直接发；没 MAC 就存包、发起解析、按调用者意愿等待结果。
int arp_output(struct net_device *dev, struct sk_buff *skb, u32 peer, u64 deadline)
{
	unsigned long flags = arch_local_irq_save();
	u64 now = monotonic_time_ns();
	struct arp_entry *entry = find_entry(dev, peer);
	bool first;
	int err = 0;

	if (entry && entry->state == ARP_PENDING && now >= entry->expires)
		complete(entry, NULL, -ETIMEDOUT, now);
	if (entry && entry->state == ARP_REACHABLE && now < entry->expires) {
		u8 mac[ETH_ADDR_LEN];

		memcpy(mac, entry->mac, sizeof(mac));
		arch_local_irq_restore(flags);
		return ethernet_output(dev, skb, mac, ETH_P_IP);
	}
	if (!entry)
		entry = new_entry(dev, peer);
	if (!entry || entry->queued == ARP_QUEUE_LIMIT ||
	    (entry->state != ARP_PENDING && entry->waiters)) {
		arch_local_irq_restore(flags);
		kfree_skb(skb);
		return -ENOSPC;
	}

	first = entry->state != ARP_PENDING;
	list_add_tail(&skb->queue_node, &entry->packets);
	entry->queued++;
	if (first) {
		entry->state = ARP_PENDING;
		entry->expires = now + ARP_TIMEOUT_NS;
		err = send_arp(dev, ARP_REQUEST, peer, NULL);
		if (err)
			complete(entry, NULL, err, now);
		else
			net_rx_wake(); /* 更新收包线程的最早超时。 */
	}
	if (!err && deadline) {
		entry->waiters++;
		err = wait_event_interruptible_until(&entry->wait, resolved, entry, deadline);
		if (!err) {
			err = entry->result;
		} else if (entry->state == ARP_PENDING) {
			list_del_init(&skb->queue_node);
			entry->queued--;
			kfree_skb(skb);
		}
		entry->waiters--;
	}
	arch_local_irq_restore(flags);
	return err;
}

static void learn(struct net_device *dev, u16 op, u32 peer, const u8 *mac)
{
	unsigned long flags = arch_local_irq_save();
	u64 now = monotonic_time_ns();
	struct arp_entry *entry = find_entry(dev, peer);

	if (entry && entry->state == ARP_PENDING && now >= entry->expires)
		complete(entry, NULL, -ETIMEDOUT, now);
	if (op == ARP_REQUEST && !entry)
		entry = new_entry(dev, peer);
	/* 只接受与当前解析对应的应答。请求须指向本机，也可用于学习。 */
	if (entry && (entry->state == ARP_PENDING || (op == ARP_REQUEST && !entry->waiters)))
		complete(entry, mac, 0, now);
	arch_local_irq_restore(flags);
}

//收到了arp
void arp_input(struct sk_buff *skb, const u8 *ethernet_src)
{
	struct net_device *dev = skb->dev;
	const struct ipv4_config *config = &dev->ipv4;
	const u8 *arp = skb->data;
	u16 op;
	u32 peer;

	if (!config->addr || skb_len(skb) < ARP_LEN || net_get_be16(arp) != 1 ||
	    net_get_be16(arp + 2) != ETH_P_IP || arp[4] != ETH_ADDR_LEN || arp[5] != 4 ||
	    net_get_be32(arp + 24) != config->addr ||
	    memcmp(arp + 8, ethernet_src, ETH_ADDR_LEN))
		goto out;
	op = net_get_be16(arp + 6);
	peer = net_get_be32(arp + 14);
	if (op != ARP_REQUEST && (op != ARP_REPLY || memcmp(arp + 18, dev->mac, ETH_ADDR_LEN)))
		goto out;
	if (peer) {
		if (peer == config->addr || !ipv4_on_link(config, peer) ||
		    !ipv4_ethernet_host(config, peer))
			goto out;
		learn(dev, op, peer, ethernet_src);
	}
	if (op == ARP_REQUEST)
		send_arp(dev, ARP_REPLY, peer, ethernet_src);
out:
	kfree_skb(skb);
}

u64 arp_next_deadline(void)
{
	u64 deadline = TIMER_NO_DEADLINE;

	for (size_t i = 0; i < ARP_CACHE_SIZE; i++)
		if (cache[i].state == ARP_PENDING && cache[i].expires < deadline)
			deadline = cache[i].expires;
	return deadline;
}

void arp_expire(void)
{
	unsigned long flags = arch_local_irq_save();
	u64 now = monotonic_time_ns();

	for (size_t i = 0; i < ARP_CACHE_SIZE; i++)
		if (cache[i].state == ARP_PENDING && now >= cache[i].expires)
			complete(&cache[i], NULL, -ETIMEDOUT, now);
	arch_local_irq_restore(flags);
}
