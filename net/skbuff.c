#include <minux/limits.h>
#include <minux/skbuff.h>
#include <minux/slab.h>

struct sk_buff *alloc_skb(size_t capacity, size_t headroom)
{
	struct sk_buff *skb;

	if (headroom > capacity || capacity > SIZE_MAX - sizeof(*skb))
		return NULL;
	skb = kmalloc(sizeof(*skb) + capacity);
	if (!skb)
		return NULL;

	INIT_LIST_HEAD(&skb->queue_node);
	skb->dev = NULL;
	skb->data = skb->head + headroom;
	skb->tail = skb->data;
	skb->end = skb->head + capacity;
	return skb;
}

void kfree_skb(struct sk_buff *skb)
{
	kfree(skb);
}

u8 *skb_put(struct sk_buff *skb, size_t len)
{
	u8 *start = skb->tail;

	if (len > skb_tailroom(skb))
		return NULL;
	skb->tail += len;
	return start;
}

u8 *skb_push(struct sk_buff *skb, size_t len)
{
	if (len > skb_headroom(skb))
		return NULL;
	skb->data -= len;
	return skb->data;
}

u8 *skb_pull(struct sk_buff *skb, size_t len)
{
	if (len > skb_len(skb))
		return NULL;
	skb->data += len;
	return skb->data;
}

bool skb_trim(struct sk_buff *skb, size_t len)
{
	if (len > skb_len(skb))
		return false;
	skb->tail = skb->data + len;
	return true;
}
