#ifndef _MINUX_HASH_H
#define _MINUX_HASH_H

#include <minux/types.h>

/* FNV-1a 加入调用者的种子，最后混合高低位，便于用低位选择桶。 */
static inline u32 hash_bytes(const void *data, size_t len, u64 seed)
{
	const u8 *bytes = data;
	u64 hash = 14695981039346656037ULL ^ seed;

	for (size_t i = 0; i < len; i++) {
		hash ^= bytes[i];
		hash *= 1099511628211ULL;
	}
	hash ^= hash >> 33;
	hash *= 0xff51afd7ed558ccdULL;
	return (u32)(hash ^ (hash >> 32));
}

/*
 * 每个桶只需一个初值为 NULL 的头指针。pprev 指向引用当前节点的指针，
 * 即桶头或前驱的 next，已知节点时可以直接摘链。同步由调用者负责。
 */
struct hash_node {
	struct hash_node *next;
	struct hash_node **pprev;
};

static inline void hash_add(struct hash_node **head, struct hash_node *node)
{
	node->next = *head;
	node->pprev = head;
	if (node->next)
		node->next->pprev = &node->next;
	*head = node;
}

/* node 必须已入桶。 */
static inline void hash_del(struct hash_node *node)
{
	*node->pprev = node->next;
	if (node->next)
		node->next->pprev = node->pprev;
	node->next = NULL;
	node->pprev = NULL;
}

#endif
