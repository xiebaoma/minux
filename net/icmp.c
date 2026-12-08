#include <minux/errno.h>
#include <minux/irq.h>
#include <minux/skbuff.h>
#include <minux/string.h>
#include <minux/wait.h>
#include "internal.h"

#define ICMP_HEADER_LEN 8U
#define ICMP_ECHO_REPLY 0U
#define ICMP_ECHO_REQUEST 8U

struct echo_waiter {
	struct list_head node;
	struct wait_queue wait;
	u32 peer;
	u16 id, seq;
	const void *data;
	size_t len;
	bool received;
};

static LIST_HEAD(echo_waiters);

static struct echo_waiter *find_echo(u32 peer, u16 id, u16 seq)
{
	struct list_head *node;

	list_for_each(node, &echo_waiters) {
		struct echo_waiter *waiter = list_entry(node, struct echo_waiter, node);

		if (waiter->peer == peer && waiter->id == id && waiter->seq == seq)
			return waiter;
	}
	return NULL;
}

static bool reply_ready(void *arg)
{
	return ((struct echo_waiter *)arg)->received;
}

int icmp_echo(u32 dst, u16 id, u16 seq, const void *data, size_t len, u64 deadline)
{
	struct echo_waiter waiter = { .peer = dst, .id = id, .seq = seq, .data = data, .len = len };
	struct sk_buff *skb;
	unsigned long flags;
	u8 *icmp;
	int err;

	if (len > IPV4_MTU - IPV4_HEADER_LEN - ICMP_HEADER_LEN)
		return -EMSGSIZE;
	if ((!data && len) || !deadline)
		return -EINVAL;
	skb = ipv4_alloc(ICMP_HEADER_LEN + len);
	if (!skb)
		return -ENOMEM;
	icmp = skb_put(skb, ICMP_HEADER_LEN + len);
	icmp[0] = ICMP_ECHO_REQUEST;
	icmp[1] = 0;
	net_put_be16(icmp + 2, 0);
	net_put_be16(icmp + 4, id);
	net_put_be16(icmp + 6, seq);
	if (len)
		memcpy(icmp + ICMP_HEADER_LEN, data, len);
	net_put_be16(icmp + 2, inet_checksum(icmp, ICMP_HEADER_LEN + len));

	init_wait_queue(&waiter.wait);
	flags = arch_local_irq_save();
	if (find_echo(dst, id, seq)) {
		arch_local_irq_restore(flags);
		kfree_skb(skb);
		return -EBUSY;
	}
	list_add_tail(&waiter.node, &echo_waiters);
	arch_local_irq_restore(flags);
	err = ipv4_output(skb, 0, dst, IPPROTO_ICMP, deadline);
	if (!err)
		err = wait_event_interruptible_until(&waiter.wait, reply_ready, &waiter, deadline);
	flags = arch_local_irq_save();
	list_del(&waiter.node);
	arch_local_irq_restore(flags);
	return err;
}

void icmp_input(struct sk_buff *skb, u32 src, u32 dst)
{
	u8 *icmp = skb->data;
	size_t len = skb_len(skb);

	if (len < ICMP_HEADER_LEN || icmp[1] || inet_checksum(icmp, len))
		goto out;
	
	//探测方 → 目标主机
	if (icmp[0] == ICMP_ECHO_REQUEST) {
		icmp[0] = ICMP_ECHO_REPLY;
		net_put_be16(icmp + 2, 0);
		net_put_be16(icmp + 2, inet_checksum(icmp, len));
		/* RX 线程不能等待 ARP，由邻居队列接管待发应答。 */
		ipv4_output(skb, dst, src, IPPROTO_ICMP, 0);
		return;
	}
	//目标主机 → 探测方
	if (icmp[0] == ICMP_ECHO_REPLY) {
		unsigned long flags = arch_local_irq_save();
		struct echo_waiter *w = find_echo(src, net_get_be16(icmp + 4), net_get_be16(icmp + 6));

		if (w && w->len == len - ICMP_HEADER_LEN &&
		    (!w->len || !memcmp(w->data, icmp + ICMP_HEADER_LEN, w->len))) {
			w->received = true;
			wake_up_all(&w->wait);
		}
		arch_local_irq_restore(flags);
	}
out:
	kfree_skb(skb);
}
