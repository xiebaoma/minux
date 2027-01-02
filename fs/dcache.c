#include <minux/bug.h>
#include <minux/container_of.h>
#include <minux/errno.h>
#include <minux/limits.h>
#include <minux/slab.h>
#include <minux/string.h>
#include "dcache.h"

_Static_assert(sizeof(struct dentry) <= 128, "dentry must fit in the 128-byte slab");

/*
 * 非根目录项同时挂在父目录的 children 和全局哈希桶上，共用一个缓存引用。
 * 挂载根仍然 hashed，但没有父目录，不参与按名查找。
 */
#define DCACHE_INITIAL_BUCKETS 256
static struct hash_node *initial_buckets[DCACHE_INITIAL_BUCKETS];
static struct hash_node **dynamic_buckets;
static size_t bucket_count = DCACHE_INITIAL_BUCKETS;
static size_t entry_count;

static struct hash_node **dcache_buckets(void)
{
	return dynamic_buckets ? dynamic_buckets : initial_buckets;
}

static void dcache_resize(size_t new_count)
{
	struct hash_node **old = dcache_buckets();
	struct hash_node **new_buckets = initial_buckets;

	/* 底层 create/mkdir 可能已经成功。分配失败时继续使用旧桶。 */
	if (new_count > DCACHE_INITIAL_BUCKETS) {
		if (new_count > SIZE_MAX / sizeof(*new_buckets))
			return;
		new_buckets = kzalloc(new_count * sizeof(*new_buckets));
		if (!new_buckets)
			return;
	}
	for (size_t i = 0; i < bucket_count; i++) {
		while (old[i]) {
			struct hash_node *node = old[i];
			struct dentry *child = container_of(node, struct dentry, hash_node);

			hash_del(node);
			hash_add(&new_buckets[child->hash & (new_count - 1)], node);
		}
	}
	kfree(dynamic_buckets);
	dynamic_buckets = new_buckets == initial_buckets ? NULL : new_buckets;
	bucket_count = new_count;
}

static struct hash_node **dcache_bucket(u32 hash)
{
	return &dcache_buckets()[hash & (bucket_count - 1)];
}

static void dentry_hash_insert(struct dentry *dentry)
{
	dentry->hash = hash_bytes(dentry->name, dentry->namelen, (uintptr_t)dentry->parent);
	hash_add(dcache_bucket(dentry->hash), &dentry->hash_node);
}

struct dentry *dentry_find_cached(const struct dentry *parent, const char *name, size_t len)
{
	u32 hash = hash_bytes(name, len, (uintptr_t)parent);
	struct hash_node *node = *dcache_bucket(hash);

	for (; node; node = node->next) {
		struct dentry *child = container_of(node, struct dentry, hash_node);

		if (child->hash == hash && child->parent == parent && child->namelen == len &&
		    !memcmp(child->name, name, len))
			return child;
	}
	return NULL;
}

void dentry_free_unattached(struct dentry *dentry)
{
	if (!dentry)
		return;
	if (dentry->name != dentry->iname)
		kfree(dentry->name);
	kfree(dentry);
}

struct dentry *dentry_alloc(const char *name, size_t len)
{
	struct dentry *dentry = kzalloc(sizeof(*dentry));

	if (!dentry)
		return NULL;
	if (len >= DNAME_INLINE_LEN) {
		dentry->name = kmalloc(len + 1);
		if (!dentry->name) {
			kfree(dentry);
			return NULL;
		}
	} else {
		dentry->name = dentry->iname;
	}
	INIT_LIST_HEAD(&dentry->children);
	INIT_LIST_HEAD(&dentry->sibling);
	dentry->namelen = len;
	dentry->refs = 1;
	if (len)
		memcpy(dentry->name, name, len);
	dentry->name[len] = '\0';
	return dentry;
}

struct dentry *dentry_get_locked(struct dentry *dentry)
{
	if (dentry) {
		BUG_ON(!dentry->refs);
		dentry->refs++;
	}
	return dentry;
}

void dentry_put_collect_locked(struct dentry *dentry, struct list_head *dead)
{
	while (dentry) {
		struct dentry *parent;

		BUG_ON(!dentry->refs);
		if (--dentry->refs)
			return;
		BUG_ON(dentry->hashed || !list_empty(&dentry->children) || dentry->mounted);
		parent = dentry->parent;
		if (parent && dentry->inode->revalidate) {
			BUG_ON(!dentry->inode->open_refs);
			dentry->inode->open_refs--;
			inode_maybe_evict_locked(dentry->inode);
		}
		/* 可睡眠挂载无硬链接，每个 inode 由唯一的 dentry 保活。
		 * 最后一个子项也可能同时交还一串已摘除的父目录。 */
		if (dead) {
			BUG_ON(dentry->inode->nlink || dentry->inode->open_refs);
			list_add_tail(&dentry->sibling, dead);
		} else {
			dentry_free_unattached(dentry);
		}
		dentry = parent;
	}
}

void dentry_attach_locked(struct dentry *parent, struct dentry *dentry, struct inode *inode)
{
	dentry->inode = inode;
	dentry->parent = dentry_get_locked(parent);
	dentry->hashed = true;
	if (inode->revalidate)
		inode->open_refs++;
	if (entry_count >= 2 * bucket_count)
		dcache_resize(2 * bucket_count);
	dentry_hash_insert(dentry);
	entry_count++;
	list_add_tail(&dentry->sibling, &parent->children);
}

void dentry_unhash_locked(struct dentry *dentry)
{
	if (!dentry || !dentry->hashed)
		return;
	BUG_ON(!dentry->parent || !list_empty(&dentry->children) || dentry->mounted);
	if (dentry->inode->revalidate)
		dentry->inode->nlink = 0;
	dentry->hashed = false;
	hash_del(&dentry->hash_node);
	list_del_init(&dentry->sibling);
	/* 退回静态桶时留出一倍余量，避免在扩容边界反复迁移。 */
	if (--entry_count == DCACHE_INITIAL_BUCKETS && dynamic_buckets)
		dcache_resize(DCACHE_INITIAL_BUCKETS);
	dentry_put_locked(dentry);
}

void dentry_move_locked(struct dentry *dentry, struct dentry *new_parent,
			const char *new_name, size_t new_len, char *long_name)
{
	struct dentry *old_parent = dentry->parent;

	BUG_ON(!dentry->hashed || !old_parent);
	/* 同目录改名也要更新索引，移动目录时子项的父指针仍然有效。 */
	hash_del(&dentry->hash_node);
	if (old_parent != new_parent) {
		list_del(&dentry->sibling);
		dentry->parent = dentry_get_locked(new_parent);
		list_add_tail(&dentry->sibling, &new_parent->children);
		dentry_put_locked(old_parent);
	}
	if (dentry->name != dentry->iname)
		kfree(dentry->name);
	if (long_name) {
		memcpy(long_name, new_name, new_len);
		long_name[new_len] = '\0';
		dentry->name = long_name;
	} else {
		memcpy(dentry->iname, new_name, new_len);
		dentry->iname[new_len] = '\0';
		dentry->name = dentry->iname;
	}
	dentry->namelen = new_len;
	dentry_hash_insert(dentry);
}

void dentry_unhash_tree_locked(struct dentry *root)
{
	struct dentry *node = root;

	while (node) {
		if (!list_empty(&node->children)) {
			node = list_first_entry(&node->children, struct dentry, sibling);
			continue;
		}
		if (node == root)
			break;
		struct dentry *parent = node->parent;

		dentry_unhash_locked(node);
		node = parent;
	}
	if (root->parent)
		dentry_unhash_locked(root);
	else {
		root->hashed = false;
		dentry_put_locked(root);
	}
}

void dentry_invalidate_child_locked(struct dentry *parent, const char *name, size_t len)
{
	struct dentry *child = dentry_find_cached(parent, name, len);

	if (child && child->inode->revalidate && !child->inode->revalidate(child->inode))
		dentry_unhash_tree_locked(child);
}

int dentry_lookup_locked(struct dentry *parent, const char *name, size_t len,
			 struct dentry **out)
{
	struct inode *dir = parent->inode;
	struct dentry *child = dentry_find_cached(parent, name, len);
	struct inode *inode;
	int err;

	if (dir->revalidate && !dir->revalidate(dir))
		return -ENOENT;
	if (child) {
		if (!child->inode->revalidate || child->inode->revalidate(child->inode)) {
			*out = child;
			return 0;
		}
		dentry_unhash_tree_locked(child);
	}
	err = dir->lookup(dir, name, len, &inode);
	if (err)
		return err;
	if (inode->lookup) {
		for (const struct dentry *anc = parent; anc; anc = anc->parent)
			if (anc->inode == inode)
				return -EIO;
	}
	child = dentry_alloc(name, len);
	if (!child) {
		if (inode->revalidate) {
			inode->nlink = 0;
			inode_maybe_evict_locked(inode);
		}
		return -ENOMEM;
	}
	dentry_attach_locked(parent, child, inode);
	*out = child;
	return 0;
}
