#ifndef _MINUX_IPV4_H
#define _MINUX_IPV4_H

#include <minux/types.h>
#include <uapi/minux/socket.h>

/* 内核地址以主机整数表示，报文中使用网络字节序。 */
#define IPV4_ADDR(a, b, c, d) (((u32)(a) << 24) | ((u32)(b) << 16) | ((u32)(c) << 8) | (u32)(d))
#define IPV4_LOOPBACK IPV4_ADDR(127, 0, 0, 1)
#define IPV4_ETH0 IPV4_ADDR(10, 0, 2, 15)
#define IPV4_NETMASK IPV4_ADDR(255, 255, 255, 0)
#define IPV4_GATEWAY IPV4_ADDR(10, 0, 2, 2)

#define IPV4_MTU 1500U
#define IPV4_HEADER_LEN 20U
struct sk_buff;

u16 inet_checksum(const void *data, size_t len);
/* 分配空包，预留 IPv4 和以太网头空间。 */
struct sk_buff *ipv4_alloc(size_t payload_len);
/* 始终接管 skb。deadline 非零时可等待 ARP，使用单调时钟绝对纳秒值。 */
int ipv4_output(struct sk_buff *skb, u32 src, u32 dst, u8 protocol, u64 deadline);

/* 普通内核线程发出 Echo Request，并等待匹配地址、ID、序号和数据的 Reply。 */
int icmp_echo(u32 dst, u16 id, u16 seq, const void *data, size_t len, u64 deadline);

#endif /* _MINUX_IPV4_H */
