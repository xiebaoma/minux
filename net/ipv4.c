#include <minux/errno.h>
#include <minux/skbuff.h>
#include <minux/string.h>
#include "internal.h"

u16 inet_checksum(const void *data, size_t len)
{
	const u8 *p = data;
	u32 sum = 0;

	while (len >= 2) {
		sum += net_get_be16(p);
		sum = (sum & 0xffff) + (sum >> 16);
		p += 2;
		len -= 2;
	}
	if (len)
		sum += (u16)p[0] << 8;
	return ~(sum + (sum >> 16));
}

//校验 IP 地址是否合法
bool ipv4_unicast(u32 addr)
{
	u32 first = addr >> 24;
	u32 host = addr & ~IPV4_NETMASK;

	return first && first < 224 && (first != 127 || addr == IPV4_LOOPBACK) &&
	       (!ipv4_on_link(addr) || (host && host != ~IPV4_NETMASK));
}

bool ipv4_local(u32 addr)
{
	return addr == IPV4_LOOPBACK || (net_eth0 && addr == IPV4_ETH0);
}

int ipv4_source(u32 bound, u32 dst, u32 *src)
{
	bool local = ipv4_local(dst);

	if (!ipv4_unicast(dst) || (!local && (!net_eth0 || bound == IPV4_LOOPBACK)))
		return -ENETUNREACH;
	if (bound && !ipv4_local(bound))
		return -EADDRNOTAVAIL;
	*src = bound ? bound : (local ? dst : IPV4_ETH0);
	return 0;
}

struct sk_buff *ipv4_alloc(size_t payload_len)
{
	const size_t headroom = ETH_HEADER_LEN + IPV4_HEADER_LEN;

	if (payload_len > IPV4_MTU - IPV4_HEADER_LEN)
		return NULL;
	return alloc_skb(headroom + payload_len, headroom);
}

int ipv4_output(struct sk_buff *skb, u32 src, u32 dst, u8 protocol, u64 deadline)
{
	bool local = ipv4_local(dst);
	size_t len = skb_len(skb);
	int err = ipv4_source(src, dst, &src);
	u8 *ip;

	if (err)
		goto drop;
	if (len > IPV4_MTU - IPV4_HEADER_LEN) {
		err = -EMSGSIZE;
		goto drop;
	}
	if (skb_headroom(skb) < IPV4_HEADER_LEN + (local ? 0 : ETH_HEADER_LEN)) {
		err = -EINVAL;
		goto drop;
	}
	ip = skb_push(skb, IPV4_HEADER_LEN);
	memset(ip, 0, IPV4_HEADER_LEN);
	ip[0] = 0x45;
	net_put_be16(ip + 2, len + IPV4_HEADER_LEN);
	net_put_be16(ip + 6, 0x4000); /* DF，发送长度受接口 MTU 限制。 */
	ip[8] = 64;
	ip[9] = protocol;
	net_put_be32(ip + 12, src);
	net_put_be32(ip + 16, dst);
	net_put_be16(ip + 10, inet_checksum(ip, IPV4_HEADER_LEN));
	if (local)
		return netdev_xmit(net_lo, skb);
	return arp_output(skb, ipv4_on_link(dst) ? dst : IPV4_GATEWAY, deadline);

drop:
	kfree_skb(skb);
	return err;
}

void ipv4_input(struct sk_buff *skb)
{
	const u8 *ip = skb->data;
	u32 src, dst;
	u16 len;
	u8 protocol;

	if (skb_len(skb) < IPV4_HEADER_LEN || ip[0] != 0x45)
		goto drop;
	len = net_get_be16(ip + 2);
	if (len < IPV4_HEADER_LEN || len > skb_len(skb) || len > IPV4_MTU ||
	    (net_get_be16(ip + 6) & 0xbfff) || !ip[8] || inet_checksum(ip, IPV4_HEADER_LEN))
		goto drop;
	src = net_get_be32(ip + 12);
	dst = net_get_be32(ip + 16);
	if (skb->dev == net_lo) {
		if (!ipv4_local(src) || !ipv4_local(dst))
			goto drop;
	} else if (dst != IPV4_ETH0 || !ipv4_unicast(src) || src == IPV4_LOOPBACK || src == IPV4_ETH0) {
		goto drop;
	}
	protocol = ip[9];
	skb_trim(skb, len); /* Ethernet 帧尾可能有填充。 */
	skb_pull(skb, IPV4_HEADER_LEN);
	switch (protocol) {
	case IPPROTO_ICMP:
		icmp_input(skb, src, dst);
		return;
	case IPPROTO_UDP:
		udp_input(skb, src, dst);
		return;
	}

drop:
	kfree_skb(skb);
}
