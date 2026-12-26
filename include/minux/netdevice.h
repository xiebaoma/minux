#ifndef _MINUX_NETDEVICE_H
#define _MINUX_NETDEVICE_H

#include <minux/list.h>

#define NET_RX_QUEUE_LIMIT 64U

struct sk_buff;

enum net_device_type {
	NETDEV_ETHERNET,
	NETDEV_LOOPBACK,
};

struct ipv4_config {
	u32 addr, netmask, gateway;
};

struct net_device {
	const char *name;
	enum net_device_type type;
	u8 mac[6];
	/* 启动时配置；启动收包线程后保持不变。addr 为 0 表示未配置。 */
	struct ipv4_config ipv4;
	/* 可选：在 net_start() 启动收包线程后开启设备后台工作，调用者关闭本地中断。 */
	int (*start)(struct net_device *dev);
	/* 回调在所有返回路径上消费 skb，可以释放它或转交给队列。 */
	int (*xmit)(struct net_device *dev, struct sk_buff *skb);
	struct list_head node;
};

/* 注册后的设备及名称在内核运行期间有效。按名称查找返回借用指针。 */
int netdev_register(struct net_device *dev);
struct net_device *netdev_get_by_name(const char *name);
/* 启动时初始化网络子系统，注册回环设备；在设备探测和中断之前调用一次。 */
int net_init(void);
/* 读取静态 IPv4 配置并启动收包线程，调用者关闭本地中断。 */
int net_start(void);

/* 普通内核上下文调用。dev 为已注册设备，调用者无条件交出独占的 skb。 */
int netdev_xmit(struct net_device *dev, struct sk_buff *skb);
/* 可在中断中调用。同样接管 skb，成功时由队列持有，否则直接释放。 */
int netif_rx(struct net_device *dev, struct sk_buff *skb);
/* 出队时将 skb 所有权交给调用者。队列为空时返回 NULL。 */
struct sk_buff *net_rx_dequeue(void);

#endif /* _MINUX_NETDEVICE_H */
