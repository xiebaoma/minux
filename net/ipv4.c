#include <minux/errno.h>
#include <minux/hwinfo.h>
#include <minux/printk.h>
#include <minux/skbuff.h>
#include <minux/sprintf.h>
#include <minux/string.h>
#include "internal.h"

static struct net_device *loopback, *ethernet;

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

bool ipv4_ethernet_host(const struct ipv4_config *config, u32 addr)
{
	u32 first = addr >> 24;
	u32 hostmask = ~config->netmask;
	u32 host = addr & hostmask;

	/* /31 和 /32 没有独立的网络地址和定向广播地址。 */
	return first && first != 127 && first < 224 &&
	       (!ipv4_on_link(config, addr) || hostmask <= 1 || (host && host != hostmask));
}

static bool parse_decimal(const char **text, unsigned int max, unsigned int *out)
{
	const char *p = *text;
	unsigned int value = 0;

	if (*p < '0' || *p > '9')
		return false;
	do {
		unsigned int digit = *p++ - '0';

		if (value > (max - digit) / 10)
			return false;
		value = value * 10 + digit;
	} while (*p >= '0' && *p <= '9');
	*text = p;
	*out = value;
	return true;
}

static bool parse_address(const char **text, u32 *out)
{
	const char *p = *text;
	u32 addr = 0;

	for (unsigned int i = 0; i < 4; i++) {
		unsigned int octet;

		if (!parse_decimal(&p, 255, &octet))
			return false;
		addr = (addr << 8) | octet;
		if (i < 3 && *p++ != '.')
			return false;
	}
	*text = p;
	*out = addr;
	return true;
}

/* 地址/前缀[,网关]。完整校验后再替换设备的启动配置。 */
static bool parse_config(const char *text, struct ipv4_config *config)
{
	unsigned int prefix;

	if (!parse_address(&text, &config->addr) || *text++ != '/' ||
	    !parse_decimal(&text, 32, &prefix))
		return false;
	config->netmask = prefix ? ~0U << (32 - prefix) : 0;
	if (!ipv4_ethernet_host(config, config->addr))
		return false;
	if (*text == ',') {
		text++;
		if (!parse_address(&text, &config->gateway) || config->gateway == config->addr ||
		    !ipv4_on_link(config, config->gateway) || !ipv4_ethernet_host(config, config->gateway))
			return false;
	}
	return !*text;
}

static void format_address(char buf[16], u32 addr)
{
	snprintf(buf, 16, "%u.%u.%u.%u", addr >> 24, (addr >> 16) & 255,
		 (addr >> 8) & 255, addr & 255);
}

static void log_config(const struct net_device *eth)
{
	char addr[16], mask[16], gateway[16] = "none";

	format_address(addr, eth->ipv4.addr);
	format_address(mask, eth->ipv4.netmask);
	if (eth->ipv4.gateway)
		format_address(gateway, eth->ipv4.gateway);
	pr_info("IPv4: %s address=%s netmask=%s gateway=%s\n", eth->name, addr, mask, gateway);
}

void ipv4_init(struct net_device *lo, struct net_device *eth)
{
	char value[HW_CMDLINE_MAX];

	lo->ipv4 = (struct ipv4_config){ .addr = IPV4_LOOPBACK, .netmask = ~0U };
	loopback = lo;
	ethernet = eth;
	if (hwinfo_cmdline_get(&boot_hwinfo, "minux.ip", value, sizeof(value))) {
		struct ipv4_config config = { 0 };

		if (!parse_config(value, &config)) {
			pr_warn("IPv4: invalid minux.ip\n");
			config = (struct ipv4_config){ 0 };
		}
		if (eth)
			eth->ipv4 = config;
		else if (config.addr)
			pr_info("IPv4: minux.ip ignored, no eth0\n");
	}
	if (eth && eth->ipv4.addr)
		log_config(eth);
}

bool ipv4_local(u32 addr)
{
	return addr && ((loopback && addr == loopback->ipv4.addr) ||
			(ethernet && addr == ethernet->ipv4.addr));
}

int ipv4_route_lookup(u32 bound, u32 dst, struct ipv4_route *route)
{
	if (bound && !ipv4_local(bound))
		return -EADDRNOTAVAIL;
	if (ipv4_local(dst)) {
		*route = (struct ipv4_route){ .dev = loopback, .src = bound ? bound : dst };
		return 0;
	}
	if (!ethernet || bound == IPV4_LOOPBACK)
		return -ENETUNREACH;

	const struct ipv4_config *config = &ethernet->ipv4;
	if (!config->addr || !ipv4_ethernet_host(config, dst))
		return -ENETUNREACH;
	//下一跳如果在直连网段内，下一跳就是dst本身，直接发起arp解析，不是的话，就必须发给网关
	u32 next_hop = ipv4_on_link(config, dst) ? dst : config->gateway;
	if (!next_hop)
		return -ENETUNREACH;
	*route = (struct ipv4_route){ .dev = ethernet, .src = config->addr, .next_hop = next_hop };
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
	struct ipv4_route route;
	int err = ipv4_route_lookup(src, dst, &route);

	if (err) {
		kfree_skb(skb);
		return err;
	}
	return ipv4_output_route(skb, &route, dst, protocol, deadline);
}

int ipv4_output_route(struct sk_buff *skb, const struct ipv4_route *route,
		      u32 dst, u8 protocol, u64 deadline)
{
	bool local = route->dev->type == NETDEV_LOOPBACK;
	size_t len = skb_len(skb);
	u8 *ip;

	if (len > IPV4_MTU - IPV4_HEADER_LEN) {
		kfree_skb(skb);
		return -EMSGSIZE;
	}
	if (skb_headroom(skb) < IPV4_HEADER_LEN + (local ? 0 : ETH_HEADER_LEN)) {
		kfree_skb(skb);
		return -EINVAL;
	}
	ip = skb_push(skb, IPV4_HEADER_LEN);
	memset(ip, 0, IPV4_HEADER_LEN);
	ip[0] = 0x45;
	net_put_be16(ip + 2, len + IPV4_HEADER_LEN);
	net_put_be16(ip + 6, 0x4000); /* DF，发送长度受接口 MTU 限制。 */
	ip[8] = 64;
	ip[9] = protocol;
	net_put_be32(ip + 12, route->src);
	net_put_be32(ip + 16, dst);
	net_put_be16(ip + 10, inet_checksum(ip, IPV4_HEADER_LEN));
	if (local)
		return netdev_xmit(route->dev, skb);
	return arp_output(route->dev, skb, route->next_hop, deadline);
}

void ipv4_input(struct sk_buff *skb)
{
	const struct net_device *dev = skb->dev;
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
	if (dev->type == NETDEV_LOOPBACK) {
		if (!ipv4_local(src) || !ipv4_local(dst))
			goto drop;
	} else if (!dev->ipv4.addr || dst != dev->ipv4.addr || src == dev->ipv4.addr ||
		   !ipv4_ethernet_host(&dev->ipv4, src)) {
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
