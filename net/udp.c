#include <minux/errno.h>
#include <minux/irq.h>
#include <minux/skbuff.h>
#include "internal.h"
#include "socket.h"

#define UDP_HEADER_LEN 8U
#define UDP_PORT_BUCKETS 64U
#define UDP_EPHEMERAL_FIRST 49152U
#define UDP_EPHEMERAL_LAST 65535U

/* 单 hart 上，端口表和共享绑定在关本地中断时访问。 */
static struct inet_dgram *bindings[UDP_PORT_BUCKETS];
static u16 next_ephemeral = UDP_EPHEMERAL_FIRST;

static u16 udp_checksum(const u8 *udp, u16 len, u32 src, u32 dst)
{
	u8 pseudo[12];
	u32 sum;

	net_put_be32(pseudo, src);
	net_put_be32(pseudo + 4, dst);
	pseudo[8] = 0;
	pseudo[9] = IPPROTO_UDP;
	net_put_be16(pseudo + 10, len);
	sum = ((u16)~inet_checksum(pseudo, sizeof(pseudo))) + ((u16)~inet_checksum(udp, len));
	return ~(sum + (sum >> 16));
}

//port % 64 决定桶号
static struct inet_dgram **port_bucket(u16 port)
{
	return &bindings[port % UDP_PORT_BUCKETS];
}

//在对应桶的冲突链上顺序查找，匹配条件是端口相等且地址兼容
static struct inet_dgram *find_binding(u32 addr, u16 port)
{
	struct inet_dgram *sock;

	for (sock = *port_bucket(port); sock; sock = sock->next_bound)
		if (sock->local.port == port && (!addr || !sock->local.addr || sock->local.addr == addr))
			return sock;
	return NULL;
}

//在 49152–65535 这个 IANA 动态端口区间里做循环扫描，
//从全局游标`next_ephemeral` 当前位置开始，每试一个端口就推进游标、绕回后继续，
//返回第一个未被`(addr, port)` 占用的端口；整个区间都满了就返回 0
static u16 ephemeral_port(u32 addr)
{
	for (unsigned int i = UDP_EPHEMERAL_FIRST; i <= UDP_EPHEMERAL_LAST; i++) {
		u16 port = next_ephemeral;

		next_ephemeral = port == UDP_EPHEMERAL_LAST ? UDP_EPHEMERAL_FIRST : port + 1U;
		if (!find_binding(addr, port))
			return port;
	}
	return 0;
}

//给一个socket找一个能用的端口，并绑定
static int udp_bind(struct inet_dgram *sock, struct inet_endpoint local)
{
	struct inet_dgram **bucket;
	u16 port = local.port;

	if (port && find_binding(local.addr, port))
		return -EADDRINUSE;
	if (!port) {
		port = ephemeral_port(local.addr);
		if (!port)
			return -EADDRINUSE;
	}
	bucket = port_bucket(port);
	local.port = port;
	sock->local = local;
	sock->next_bound = *bucket;
	*bucket = sock;
	return 0;
}

static void udp_unbind(struct inet_dgram *sock)
{
	struct inet_dgram **binding = port_bucket(sock->local.port);

	while (*binding != sock)
		binding = &(*binding)->next_bound;
	*binding = sock->next_bound;
}

//把刚收到的这个 UDP 包放进 已经存在的 某个 socket 的接收队列
void udp_input(struct sk_buff *skb, u32 src, u32 dst)
{
	const u8 *udp = skb->data;
	struct inet_endpoint peer;
	unsigned long irq;
	u16 len, port;

	if (skb_len(skb) < UDP_HEADER_LEN)
		goto drop;
	len = net_get_be16(udp + 4);
	port = net_get_be16(udp + 2);
	if (len < UDP_HEADER_LEN || len > skb_len(skb) || !port ||
	    (net_get_be16(udp + 6) && udp_checksum(udp, len, src, dst)))
		goto drop;
	peer = (struct inet_endpoint){ .addr = src, .port = net_get_be16(udp) };
	skb_trim(skb, len);
	skb_pull(skb, UDP_HEADER_LEN);
	irq = arch_local_irq_save();
	inet_dgram_enqueue(find_binding(dst, port), skb, peer);
	arch_local_irq_restore(irq);
	return;

drop:
	kfree_skb(skb);
}

static int udp_send_route(struct inet_dgram *sock, u32 dst, struct ipv4_route *route, u16 *port)
{
	unsigned long irq = arch_local_irq_save();
	int err = ipv4_route_lookup(sock->local.addr, dst, route);

	if (!err && !sock->local.port && udp_bind(sock, (struct inet_endpoint){ 0 }))
		err = -EAGAIN;
	*port = sock->local.port;
	arch_local_irq_restore(irq);
	return err;
}

static int udp_send(struct inet_dgram *sock, struct sk_buff *skb, struct inet_endpoint dst)
{
	struct ipv4_route route;
	u8 *udp = skb->data;
	u16 total = skb_len(skb);
	u16 checksum, port;
	int err = dst.port ? udp_send_route(sock, dst.addr, &route, &port) : -EINVAL;

	if (err) {
		kfree_skb(skb);
		return err;
	}
	net_put_be16(udp, port);
	net_put_be16(udp + 2, dst.port);
	net_put_be16(udp + 4, total);
	net_put_be16(udp + 6, 0);
	checksum = udp_checksum(udp, total, route.src, dst.addr);
	/* IPv4 UDP 的零校验字段表示未提供校验和。 */
	net_put_be16(udp + 6, checksum ? checksum : 0xffff);
	return ipv4_output_route(skb, &route, dst.addr, IPPROTO_UDP, 0);
}

struct inet_dgram_ops udp_dgram_ops;

void udp_init(void)
{
	udp_dgram_ops.header_len = UDP_HEADER_LEN;
	udp_dgram_ops.bind = udp_bind;
	udp_dgram_ops.unbind = udp_unbind;
	udp_dgram_ops.send = udp_send;
}
