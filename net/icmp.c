#include <minux/errno.h>
#include <minux/irq.h>
#include <minux/skbuff.h>
#include <minux/string.h>
#include <minux/wait.h>
#include <uapi/minux/icmp.h>
#include "internal.h"
#include "socket.h"

#define PING_ID_BUCKETS 64U

struct echo_waiter {
	struct list_head node;
	struct wait_queue wait;
	u32 peer;
	u16 id, seq;
	const void *data;
	size_t len;
	bool received;
};

static struct list_head echo_waiters;
static struct inet_dgram *ping_sockets[PING_ID_BUCKETS];
static u16 next_ping_id = 1;

/* 标识符表与内核 Echo 等待者在关本地中断时访问。 */
static struct inet_dgram **ping_bucket(u16 id)
{
	return &ping_sockets[id % PING_ID_BUCKETS];
}

static struct inet_dgram *find_ping_socket(u16 id)
{
	struct inet_dgram *sock;

	for (sock = *ping_bucket(id); sock; sock = sock->next_bound)
		if (sock->local.port == id)
			return sock;
	return NULL;
}

static bool ping_id_in_use(u16 id)
{
	struct list_head *node;

	if (find_ping_socket(id))
		return true;
	list_for_each(node, &echo_waiters) {
		const struct echo_waiter *waiter = list_entry(node, struct echo_waiter, node);
		if (waiter->id == id)
			return true;
	}
	return false;
}

static u16 allocate_ping_id(void)
{
	for (unsigned int i = 0; i < 0xffffU; i++) {
		u16 id = next_ping_id;

		next_ping_id = id == 0xffffU ? 1U : id + 1U;
		if (!ping_id_in_use(id))
			return id;
	}
	return 0;
}

static int ping_bind(struct inet_dgram *sock, struct inet_endpoint local)
{
	struct inet_dgram **bucket;

	if (local.port) {
		if (ping_id_in_use(local.port))
			return -EADDRINUSE;
	} else {
		local.port = allocate_ping_id();
		if (!local.port)
			return -EADDRINUSE;
	}
	bucket = ping_bucket(local.port);
	sock->local = local;
	sock->next_bound = *bucket;
	*bucket = sock;
	return 0;
}

static void ping_unbind(struct inet_dgram *sock)
{
	struct inet_dgram **binding = ping_bucket(sock->local.port);

	while (*binding != sock)
		binding = &(*binding)->next_bound;
	*binding = sock->next_bound;
}

static void set_checksum(u8 *icmp, size_t len)
{
	net_put_be16(icmp + 2, 0);
	net_put_be16(icmp + 2, inet_checksum(icmp, len));
}

static int ping_send(struct inet_dgram *sock, struct sk_buff *skb, struct inet_endpoint dest)
{
	struct ipv4_route route;
	u8 *icmp = skb->data;
	size_t len = skb_len(skb);
	unsigned long flags;
	u16 id;
	int err;

	if (len < ICMP_HEADER_LEN || icmp[0] != ICMP_ECHO || icmp[1]) {
		kfree_skb(skb);
		return -EINVAL;
	}
	flags = arch_local_irq_save();
	err = ipv4_route_lookup(sock->local.addr, dest.addr, &route);
	if (!err && !sock->local.port && ping_bind(sock, (struct inet_endpoint){ 0 }))
		err = -EAGAIN;
	id = sock->local.port;
	arch_local_irq_restore(flags);
	if (err) {
		kfree_skb(skb);
		return err;
	}
	/* 用户指定类型、序号和负载，内核写入套接字标识符和校验和。 */
	net_put_be16(icmp + 4, id);
	set_checksum(icmp, len);
	return ipv4_output_route(skb, &route, dest.addr, IPPROTO_ICMP, 0);
}

struct inet_dgram_ops icmp_dgram_ops;

void icmp_init(void)
{
	INIT_LIST_HEAD(&echo_waiters);
	icmp_dgram_ops.bind = ping_bind;
	icmp_dgram_ops.unbind = ping_unbind;
	icmp_dgram_ops.send = ping_send;
}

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
	icmp[0] = ICMP_ECHO;
	icmp[1] = 0;
	net_put_be16(icmp + 4, id);
	net_put_be16(icmp + 6, seq);
	if (len)
		memcpy(icmp + ICMP_HEADER_LEN, data, len);
	set_checksum(icmp, ICMP_HEADER_LEN + len);

	init_wait_queue(&waiter.wait);
	flags = arch_local_irq_save();
	if (find_ping_socket(id) || find_echo(dst, id, seq)) {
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
	if (icmp[0] == ICMP_ECHO) {
		icmp[0] = ICMP_ECHOREPLY;
		set_checksum(icmp, len);
		/* RX 线程不能等待 ARP，由邻居队列接管待发应答。 */
		ipv4_output(skb, dst, src, IPPROTO_ICMP, 0);
		return;
	}
	//目标主机 → 探测方
	if (icmp[0] == ICMP_ECHOREPLY) {
		u16 id = net_get_be16(icmp + 4);
		unsigned long flags = arch_local_irq_save();
		struct inet_dgram *sock = find_ping_socket(id);
		struct echo_waiter *w;

		if (sock && (!sock->local.addr || sock->local.addr == dst)) {
			inet_dgram_enqueue(sock, skb, (struct inet_endpoint){ .addr = src });
			arch_local_irq_restore(flags);
			return;
		}
		w = find_echo(src, id, net_get_be16(icmp + 6));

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
