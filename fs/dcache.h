#ifndef _MINUX_DCACHE_H
#define _MINUX_DCACHE_H

#include <minux/fs.h>

struct dentry *dentry_alloc(const char *name, size_t len);
void dentry_free_unattached(struct dentry *dentry);

/* 以下操作由 VFS 持有 fs_lock 串行化。 */
struct dentry *dentry_find_cached(const struct dentry *parent, const char *name, size_t len);
struct dentry *dentry_get_locked(struct dentry *dentry);
void dentry_put_collect_locked(struct dentry *dentry, struct list_head *dead);
void dentry_attach_locked(struct dentry *parent, struct dentry *dentry, struct inode *inode);
void dentry_unhash_locked(struct dentry *dentry);
void dentry_unhash_tree_locked(struct dentry *root);
void dentry_move_locked(struct dentry *dentry, struct dentry *new_parent,
			const char *new_name, size_t new_len, char *long_name);
int dentry_lookup_locked(struct dentry *parent, const char *name, size_t len,
			 struct dentry **out);
void dentry_invalidate_child_locked(struct dentry *parent, const char *name, size_t len);

static inline void dentry_put_locked(struct dentry *dentry)
{
	dentry_put_collect_locked(dentry, NULL);
}

static inline void inode_maybe_evict_locked(struct inode *node)
{
	if (node && !node->nlink && !node->open_refs && node->evict)
		node->evict(node);
}

#endif
