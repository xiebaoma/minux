#ifndef _MINUX_NET_SOCKET_H
#define _MINUX_NET_SOCKET_H

#include <minux/wait.h>

struct sk_buff;

struct inet_endpoint {
	u32 addr;
	u16 port;
};

struct inet_dgram {
	const struct inet_dgram_ops *ops;
	struct inet_dgram *next_bound;
	struct inet_endpoint local;
	struct list_head rx;
	struct wait_queue readable;
	unsigned int queued;
	u64 ino;
};

struct inet_dgram_ops {
	size_t header_len;
	/* 绑定与解绑在关本地中断时调用。 */
	int (*bind)(struct inet_dgram *sock, struct inet_endpoint local);
	void (*unbind)(struct inet_dgram *sock);
	/* send 在所有路径上接管 skb，已为协议预留 header_len 个字节。 */
	int (*send)(struct inet_dgram *sock, struct sk_buff *skb, struct inet_endpoint dest);
};

extern const struct inet_dgram_ops udp_dgram_ops, icmp_dgram_ops;

/* 关本地中断时调用。队列接管 skb，无法入队时直接释放。 */
void inet_dgram_enqueue(struct inet_dgram *sock, struct sk_buff *skb, struct inet_endpoint peer);

#endif /* _MINUX_NET_SOCKET_H */
