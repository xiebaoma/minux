#ifndef _MINUX_NET_INTERNAL_H
#define _MINUX_NET_INTERNAL_H

#include <minux/ipv4.h>
#include <minux/netdevice.h>

#define ETH_HEADER_LEN 14U
#define ETH_P_IP 0x0800U
#define ETH_P_ARP 0x0806U
#define ETH_ADDR_LEN 6U

struct ipv4_route {
	struct net_device *dev;
	u32 src, next_hop;
};

static inline u16 net_get_be16(const u8 *p)
{
	return (u16)p[0] << 8 | p[1];
}

static inline u32 net_get_be32(const u8 *p)
{
	return (u32)net_get_be16(p) << 16 | net_get_be16(p + 2);
}

static inline void net_put_be16(u8 *p, u16 value)
{
	p[0] = value >> 8;
	p[1] = value;
}

static inline void net_put_be32(u8 *p, u32 value)
{
	net_put_be16(p, value >> 16);
	net_put_be16(p + 2, value);
}

static inline bool ipv4_on_link(const struct ipv4_config *config, u32 addr)
{
	return (addr & config->netmask) == (config->addr & config->netmask);
}

int loopback_init(void);
void net_rx_init(void);
void icmp_init(void);
void udp_init(void);
void net_socket_init(void);
void net_rx_wake(void);
bool net_rx_ready(void);
void ethernet_input(struct sk_buff *skb);
int ethernet_output(struct net_device *dev, struct sk_buff *skb, const u8 *dst, u16 type);
void ipv4_init(struct net_device *lo, struct net_device *eth);
bool ipv4_ethernet_host(const struct ipv4_config *config, u32 addr);
bool ipv4_local(u32 addr);
int ipv4_route_lookup(u32 bound, u32 dst, struct ipv4_route *route);
/* 接管 skb，使用此次发送选出的路由。 */
int ipv4_output_route(struct sk_buff *skb, const struct ipv4_route *route,
		      u32 dst, u8 protocol, u64 deadline);
void ipv4_input(struct sk_buff *skb);
void icmp_input(struct sk_buff *skb, u32 src, u32 dst);
void udp_input(struct sk_buff *skb, u32 src, u32 dst);
int arp_output(struct net_device *dev, struct sk_buff *skb, u32 peer, u64 deadline);
void arp_input(struct sk_buff *skb, const u8 *ethernet_src);
/* 在关本地中断的区间内调用。 */
u64 arp_next_deadline(void);
void arp_expire(void);

#endif /* _MINUX_NET_INTERNAL_H */
