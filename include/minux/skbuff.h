#ifndef _MINUX_SKBUFF_H
#define _MINUX_SKBUFF_H

#include <minux/list.h>

struct net_device;

/* head <= data <= tail <= end，有效数据是 [data, tail)。 */
struct sk_buff {
	struct list_head queue_node;
	struct net_device *dev;
	u8 *data;
	u8 *tail;
	u8 *end;
	u8 head[];
};

/* capacity 包含两端预留空间。成功时返回一个由调用者持有的空包。 */
struct sk_buff *alloc_skb(size_t capacity, size_t headroom);
void kfree_skb(struct sk_buff *skb);

static inline size_t skb_len(const struct sk_buff *skb)
{
	return skb->tail - skb->data;
}

static inline size_t skb_headroom(const struct sk_buff *skb)
{
	return skb->data - skb->head;
}

static inline size_t skb_tailroom(const struct sk_buff *skb)
{
	return skb->end - skb->tail;
}

/* 越界时返回 NULL，缓冲区保持原样。put/push 返回新增区域的起点。 */
u8 *skb_put(struct sk_buff *skb, size_t len);
u8 *skb_push(struct sk_buff *skb, size_t len);
u8 *skb_pull(struct sk_buff *skb, size_t len);
/* 将有效数据截短到 len。len 超过当前长度时返回 false，缓冲区保持原样。 */
bool skb_trim(struct sk_buff *skb, size_t len);

#endif /* _MINUX_SKBUFF_H */
