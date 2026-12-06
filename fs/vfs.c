#include <minux/block.h>
#include <minux/bug.h>
#include <minux/container_of.h>
#include <minux/errno.h>
#include <minux/fcntl.h>
#include <minux/fs.h>
#include <minux/limits.h>
#include <minux/page.h>
#include <minux/slab.h>
#include <minux/string.h>

/* 串行化名字空间挂载、目录项缓存、路径查找、inode 缓存更新和 ramfs 文件修改。 */
static struct spinlock fs_lock = SPINLOCK_INIT;
static unsigned long next_vfs_dev = VFS_PIPE_DEV;

struct path vfs_root;
struct inode *root_inode;

static void dentry_free_unattached(struct dentry *dentry)
{
	if (!dentry)
		return;
	if (dentry->name != dentry->iname)
		kfree(dentry->name);
	kfree(dentry);
}

static struct dentry *dentry_alloc(const char *name, size_t len)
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

static struct dentry *dentry_get_locked(struct dentry *dentry)
{
	if (dentry) {
		BUG_ON(!dentry->refs);
		dentry->refs++;
	}
	return dentry;
}

static void inode_maybe_evict_locked(struct inode *node)
{
	if (node && !node->nlink && !node->open_refs && node->evict)
		node->evict(node);
}

static void dentry_put_locked(struct dentry *dentry)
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
		dentry_free_unattached(dentry);
		dentry = parent;
	}
}

static void path_get_locked(const struct path *path)
{
	if (path && path->mnt && path->dentry) {
		dentry_get_locked(path->dentry);
		if (path->dentry->inode)
			path->dentry->inode->open_refs++;
	}
}

static void path_put_locked(struct path *path)
{
	if (!path)
		return;
	if (path->dentry) {
		struct inode *node = path->dentry->inode;

		dentry_put_locked(path->dentry);
		if (node) {
			BUG_ON(!node->open_refs);
			node->open_refs--;
			inode_maybe_evict_locked(node);
		}
	}
	*path = (struct path){ 0 };
}

static void dentry_attach(struct dentry *parent, struct dentry *dentry, struct inode *inode)
{
	dentry->inode = inode;
	dentry->parent = dentry_get_locked(parent);
	dentry->hashed = true;
	if (inode->revalidate)
		inode->open_refs++;
	list_add_tail(&dentry->sibling, &parent->children);
}

static void dentry_unhash_locked(struct dentry *dentry)
{
	if (!dentry || !dentry->hashed)
		return;
	BUG_ON(!list_empty(&dentry->children) || dentry->mounted);
	if (dentry->inode->revalidate)
		dentry->inode->nlink = 0;
	dentry->hashed = false;
	list_del_init(&dentry->sibling);
	dentry_put_locked(dentry);
}

static void dentry_move_locked(struct dentry *dentry, struct dentry *new_parent,
			       const char *new_name, size_t new_len, char *long_name)
{
	struct dentry *old_parent = dentry->parent;

	BUG_ON(!dentry->hashed || !old_parent);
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
}

static struct dentry *dentry_find_cached(const struct dentry *dir, const char *name, size_t len)
{
	struct dentry *child;

	list_for_each_entry(child, &dir->children, sibling)
		if (child->namelen == len && !memcmp(child->name, name, len))
			return child;
	return NULL;
}

static void dentry_unhash_tree_locked(struct dentry *root)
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

static struct vfsmount *alloc_vfsmount(struct inode *root, void (*release)(struct inode *))
{
	struct vfsmount *mnt = kzalloc(sizeof(*mnt));
	struct dentry *droot = dentry_alloc(NULL, 0);

	if (!mnt || !droot) {
		dentry_free_unattached(droot);
		kfree(mnt);
		return NULL;
	}
	droot->inode = root;
	droot->hashed = true;
	INIT_LIST_HEAD(&mnt->mounts);
	INIT_LIST_HEAD(&mnt->child);
	mnt->dev = __atomic_add_fetch(&next_vfs_dev, 1, __ATOMIC_RELAXED);
	mnt->root = droot;
	mnt->release = release;
	return mnt;
}

int vfs_mount_root(struct inode *root, void (*release)(struct inode *), struct path *out)
{
	struct vfsmount *mnt;

	if (!root || !out)
		return -EINVAL;
	if (!root->lookup)
		return -ENOTDIR;
	mnt = alloc_vfsmount(root, release);
	if (!mnt)
		return -ENOMEM;
	*out = (struct path){ .mnt = mnt, .dentry = mnt->root };
	return 0;
}

int vfs_mount(const struct path *mountpoint, struct inode *root, void (*release)(struct inode *))
{
	struct vfsmount *mnt, *sub;
	unsigned long irq;

	if (!mountpoint || !mountpoint->mnt || !mountpoint->dentry || !root)
		return -EINVAL;
	if (!mountpoint->dentry->inode->lookup || !root->lookup)
		return -ENOTDIR;
	if (mountpoint->dentry->inode->revalidate)
		return -EINVAL;
	mnt = alloc_vfsmount(root, release);
	if (!mnt)
		return -ENOMEM;

	irq = spin_lock_irqsave(&fs_lock);
	list_for_each_entry(sub, &mountpoint->mnt->mounts, child) {
		if (sub->mountpoint == mountpoint->dentry) {
			dentry_unhash_tree_locked(mnt->root);
			spin_unlock_irqrestore(&fs_lock, irq);
			kfree(mnt);
			return -EEXIST;
		}
	}
	mnt->parent = mountpoint->mnt;
	mnt->mountpoint = dentry_get_locked(mountpoint->dentry);
	mountpoint->dentry->mounted++;
	list_add_tail(&mnt->child, &mountpoint->mnt->mounts);
	spin_unlock_irqrestore(&fs_lock, irq);
	return 0;
}

static void umount_tree_locked(struct vfsmount *top)
{
	struct vfsmount *mnt = top;

	if (!top)
		return;
	for (;;) {
		if (!list_empty(&mnt->mounts)) {
			mnt = list_first_entry(&mnt->mounts, struct vfsmount, child);
			continue;
		}
		struct vfsmount *parent = (mnt == top) ? NULL : mnt->parent;
		struct inode *root = mnt->root->inode;
		void (*release)(struct inode *) = mnt->release;

		if (mnt->parent) {
			list_del(&mnt->child);
			BUG_ON(!mnt->mountpoint->mounted);
			mnt->mountpoint->mounted--;
			dentry_put_locked(mnt->mountpoint);
		}
		dentry_unhash_tree_locked(mnt->root);
		kfree(mnt);
		if (release)
			release(root);
		if (!parent)
			return;
		mnt = parent;
	}
}

void vfs_umount_tree(struct vfsmount *mnt)
{
	unsigned long irq = spin_lock_irqsave(&fs_lock);

	umount_tree_locked(mnt);
	spin_unlock_irqrestore(&fs_lock, irq);
}

void vfs_set_root(const struct path *root)
{
	unsigned long irq = spin_lock_irqsave(&fs_lock);
	struct path prev = vfs_root;

	if (root && root->mnt && root->dentry) {
		path_get_locked(root);
		vfs_root = *root;
		root_inode = root->dentry->inode;
	} else {
		vfs_root = (struct path){ 0 };
		root_inode = NULL;
	}
	path_put_locked(&prev);
	spin_unlock_irqrestore(&fs_lock, irq);
}

void vfs_fs_init_root(struct fs_struct *fs)
{
	unsigned long irq = spin_lock_irqsave(&fs_lock);

	*fs = (struct fs_struct){ .root = vfs_root, .pwd = vfs_root };
	path_get_locked(&fs->root);
	path_get_locked(&fs->pwd);
	spin_unlock_irqrestore(&fs_lock, irq);
}

void vfs_fs_clone(struct fs_struct *dst, const struct fs_struct *src)
{
	unsigned long irq = spin_lock_irqsave(&fs_lock);

	*dst = *src;
	path_get_locked(&dst->root);
	path_get_locked(&dst->pwd);
	spin_unlock_irqrestore(&fs_lock, irq);
}

void vfs_fs_set_pwd(struct fs_struct *fs, const struct path *pwd)
{
	unsigned long irq = spin_lock_irqsave(&fs_lock);
	struct path prev = fs->pwd;

	path_get_locked(pwd);
	fs->pwd = *pwd;
	path_put_locked(&prev);
	spin_unlock_irqrestore(&fs_lock, irq);
}

void vfs_fs_release(struct fs_struct *fs)
{
	unsigned long irq = spin_lock_irqsave(&fs_lock);

	path_put_locked(&fs->pwd);
	path_put_locked(&fs->root);
	spin_unlock_irqrestore(&fs_lock, irq);
}

static void follow_mounts(struct path *path)
{
	while (path->dentry->mounted) {
		struct vfsmount *sub;
		bool stepped = false;

		list_for_each_entry(sub, &path->mnt->mounts, child) {
			if (sub->mountpoint == path->dentry) {
				path->mnt = sub;
				path->dentry = sub->root;
				stepped = true;
				break;
			}
		}
		if (!stepped)
			break;
	}
}

void vfs_invalidate_child(const struct path *dir, const char *name, size_t len)
{
	unsigned long irq = spin_lock_irqsave(&fs_lock);
	struct path path = *dir;
	struct dentry *child;

	follow_mounts(&path);
	child = dentry_find_cached(path.dentry, name, len);
	if (child && child->inode->revalidate && !child->inode->revalidate(child->inode))
		dentry_unhash_tree_locked(child);
	spin_unlock_irqrestore(&fs_lock, irq);
}

static void step_up(struct path *cur, const struct path *root)
{
	while (cur->dentry != root->dentry || cur->mnt != root->mnt) {
		if (cur->dentry != cur->mnt->root) {
			cur->dentry = cur->dentry->parent;
			break;
		}
		if (!cur->mnt->parent)
			break;
		cur->dentry = cur->mnt->mountpoint;
		cur->mnt = cur->mnt->parent;
	}
}

static int lookup_child_locked(struct dentry *parent, const char *name, size_t len,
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
	dentry_attach(parent, child, inode);
	*out = child;
	return 0;
}

static int walk_locked(const struct path *start, const struct path *root,
		       const char *path, int flags, struct path *out, bool *created)
{
	struct path cur;
	const char *p = path;

	if (!root || !root->mnt || !root->dentry || !path || !out)
		return -EINVAL;
	if (flags & ~(O_CREAT | O_EXCL))
		return -EINVAL;
	if (!*p)
		return -ENOENT;
	for (size_t i = 0; path[i]; i++)
		if (i == VFS_PATH_MAX - 1)
			return -ENAMETOOLONG;
	if (*p == '/') {
		cur = *root;
	} else {
		if (!start || !start->mnt || !start->dentry)
			return -EINVAL;
		cur = *start;
	}

	while (*p) {
		struct inode *dir = cur.dentry->inode;
		struct dentry *child;
		const char *name;
		size_t len;
		int err;

		if (!dir->lookup)
			return -ENOTDIR;
		while (*p == '/')
			p++;
		name = p;
		while (*p && *p != '/')
			p++;
		len = p - name;
		if (!len || (len == 1 && *name == '.'))
			continue;
		if (len == 2 && name[0] == '.' && name[1] == '.') {
			step_up(&cur, root);
			continue;
		}

		err = lookup_child_locked(cur.dentry, name, len, &child);
		if (err == -ENOENT && !*p && (flags & O_CREAT)) {
			struct inode *inode;

			if (!dir->nlink)
				return -ENOENT;
			if (!dir->create)
				return -EROFS;
			child = dentry_alloc(name, len);
			if (!child)
				return -ENOMEM;
			err = dir->create(dir, name, len, &inode);
			if (err) {
				dentry_free_unattached(child);
				return err;
			}
			dentry_attach(cur.dentry, child, inode);
			*out = (struct path){ .mnt = cur.mnt, .dentry = child };
			if (created)
				*created = true;
			return 0;
		}
		if (err)
			return err;
		cur.dentry = child;
		follow_mounts(&cur);
	}
	if (cur.dentry->inode->revalidate && !cur.dentry->inode->revalidate(cur.dentry->inode))
		return -ENOENT;
	if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL))
		return -EEXIST;
	*out = cur;
	return 0;
}

int path_walk(const struct path *start, const struct path *root, const char *path, int flags,
	      struct path *out)
{
	unsigned long irq = spin_lock_irqsave(&fs_lock);
	int err = walk_locked(start, root, path, flags, out, NULL);

	spin_unlock_irqrestore(&fs_lock, irq);
	return err;
}

static int path_name_locked(const struct path *path, const struct path *root,
			    char *buf, size_t size)
{
	struct path cur;
	size_t len = 0;

	if (!path || !path->mnt || !path->dentry || !root || !root->mnt || !root->dentry)
		return -EINVAL;
	if (size && !buf)
		return -EINVAL;
	if (!path->dentry->hashed)
		return -ENOENT;
	if (path->dentry == root->dentry && path->mnt == root->mnt) {
		if (size < 2)
			return -ERANGE;
		buf[0] = '/';
		buf[1] = '\0';
		return 1;
	}

	cur = *path;
	while (cur.dentry != root->dentry || cur.mnt != root->mnt) {
		if (!cur.dentry->hashed)
			return -ENOENT;
		if (cur.dentry == cur.mnt->root) {
			if (!cur.mnt->parent)
				return -ENOENT;
			cur.dentry = cur.mnt->mountpoint;
			cur.mnt = cur.mnt->parent;
			continue;
		}
		if (cur.dentry->namelen + 1 > SIZE_MAX - len)
			return -ERANGE;
		len += 1 + cur.dentry->namelen;
		cur.dentry = cur.dentry->parent;
	}
	if (len > INT_MAX || len >= size)
		return -ERANGE;

	buf[len] = '\0';
	size_t pos = len;
	cur = *path;
	while (cur.dentry != root->dentry || cur.mnt != root->mnt) {
		if (cur.dentry == cur.mnt->root) {
			cur.dentry = cur.mnt->mountpoint;
			cur.mnt = cur.mnt->parent;
			continue;
		}
		pos -= cur.dentry->namelen;
		memcpy(buf + pos, cur.dentry->name, cur.dentry->namelen);
		buf[--pos] = '/';
		cur.dentry = cur.dentry->parent;
	}
	BUG_ON(pos != 0);
	return (int)len;
}

int vfs_path_name(const struct path *path, const struct path *root, char *buf, size_t size)
{
	unsigned long irq = spin_lock_irqsave(&fs_lock);
	int res = path_name_locked(path, root, buf, size);

	spin_unlock_irqrestore(&fs_lock, irq);
	return res;
}

static int lookup_compat_locked(struct inode *root, const char *path, int flags,
				struct inode **out)
{
	struct path tmp_root, resolved;
	int err;

	if (!root || !out)
		return -EINVAL;
	if (!path || !*path)
		return -ENOENT;
	if (*path != '/')
		return -EINVAL;
	if (vfs_root.mnt && root == vfs_root.dentry->inode) {
		err = walk_locked(&vfs_root, &vfs_root, path, flags, &resolved, NULL);
		if (!err)
			*out = resolved.dentry->inode;
		return err;
	}
	err = vfs_mount_root(root, NULL, &tmp_root);
	if (err)
		return err;
	err = walk_locked(&tmp_root, &tmp_root, path, flags, &resolved, NULL);
	if (!err) {
		/* 兼容接口返回借用指针，临时挂载的动态项会随卸载回收。 */
		if (resolved.dentry->inode->revalidate)
			err = -EINVAL;
		else
			*out = resolved.dentry->inode;
	}
	umount_tree_locked(tmp_root.mnt);
	return err;
}

int vfs_lookup(struct inode *root, const char *path, struct inode **out)
{
	unsigned long irq = spin_lock_irqsave(&fs_lock);
	int err = lookup_compat_locked(root, path, 0, out);

	spin_unlock_irqrestore(&fs_lock, irq);
	return err;
}

static int check_open_flags(int flags, bool allow_dir)
{
	int allowed = O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC | FILE_STATUS_FLAGS |
		      (allow_dir ? O_DIRECTORY : 0);
	int access = flags & O_ACCMODE;

	if ((flags & ~allowed) || access == O_ACCMODE ||
	    ((flags & O_TRUNC) && access == O_RDONLY) ||
	    ((flags & (O_DIRECTORY | O_CREAT)) == (O_DIRECTORY | O_CREAT)))
		return -EINVAL;
	return 0;
}

static int open_locked(const struct path *start, const struct path *root,
		       const char *path, int flags, bool allow_dir, struct file *out)
{
	struct path resolved;
	struct inode *node;
	struct file_snapshot *snapshot = NULL;
	bool created = false;
	int access = flags & O_ACCMODE;
	int err = check_open_flags(flags, allow_dir);

	if (err)
		return err;
	err = walk_locked(start, root, path, flags & (O_CREAT | O_EXCL), &resolved, &created);
	if (err)
		return err;
	node = resolved.dentry->inode;
	if (node->lookup) {
		if (!allow_dir || access != O_RDONLY || (flags & (O_CREAT | O_TRUNC)))
			return -EISDIR;
		path_get_locked(&resolved);
		node->open_refs++;
		*out = (struct file){
			.path = resolved, .inode = node, .access = O_RDONLY,
			.flags = flags & (FILE_STATUS_FLAGS | O_DIRECTORY), .refs = 1,
		};
		return 0;
	}
	if (flags & O_DIRECTORY)
		return -ENOTDIR;
	/* create 已经初始化了一个空文件。 */
	bool truncate = (flags & O_TRUNC) && !created;
	if (node->stream) {
		if ((access != O_WRONLY && !node->stream->read) ||
		    (access != O_RDONLY && !node->stream->write))
			return -EACCES;
	} else if ((access != O_RDONLY && !node->write) || (truncate && !node->truncate)) {
		return -EROFS;
	}
	if (truncate && node->truncate) {
		err = node->truncate(node);
		if (err)
			return err;
	}
	if (node->snapshot) {
		err = node->snapshot(node, &snapshot);
		if (err)
			return err;
	}
	path_get_locked(&resolved);
	node->open_refs++;
	*out = (struct file){
		.path = resolved, .inode = node, .stream = node->stream,
		.snapshot = snapshot,
		.access = access, .flags = flags & FILE_STATUS_FLAGS, .refs = 1,
	};
	return 0;
}

int vfs_open_path(const struct path *start, const struct path *root, const char *path,
		  int flags, struct file *out)
{
	unsigned long irq;
	int err;

	if (!out)
		return -EINVAL;
	irq = spin_lock_irqsave(&fs_lock);
	err = open_locked(start, root, path, flags, true, out);
	spin_unlock_irqrestore(&fs_lock, irq);
	return err;
}

void vfs_close(struct file *file)
{
	unsigned long irq;
	struct inode *node;

	if (!file)
		return;
	irq = spin_lock_irqsave(&fs_lock);
	kfree(file->snapshot);
	file->snapshot = NULL;
	node = file->inode;
	file->inode = NULL;
	path_put_locked(&file->path);
	if (node) {
		BUG_ON(!node->open_refs);
		node->open_refs--;
		inode_maybe_evict_locked(node);
	}
	spin_unlock_irqrestore(&fs_lock, irq);
}

enum last_type {
	LAST_NORM,
	LAST_ROOT,
	LAST_DOT,
	LAST_DOTDOT,
};

struct parent_walk {
	struct path dir;
	const char *name;
	size_t len;
	enum last_type type;
	bool trailing_slash;
};

static int walk_parent_locked(const struct path *start, const struct path *root,
			      const char *path, struct parent_walk *out)
{
	struct path cur;
	const char *p = path;

	if (!root || !root->mnt || !root->dentry || !path || !out)
		return -EINVAL;
	if (!*p)
		return -ENOENT;
	for (size_t i = 0; path[i]; i++)
		if (i == VFS_PATH_MAX - 1)
			return -ENAMETOOLONG;
	if (*p == '/') {
		cur = *root;
		while (*p == '/')
			p++;
		if (!*p) {
			*out = (struct parent_walk){
				.dir = cur, .type = LAST_ROOT, .trailing_slash = true,
			};
			return 0;
		}
	} else {
		if (!start || !start->mnt || !start->dentry)
			return -EINVAL;
		cur = *start;
	}

	for (;;) {
		struct inode *dir = cur.dentry->inode;
		struct dentry *child;
		const char *name = p;
		size_t len;
		bool slash;
		int err;

		if (!dir->lookup)
			return -ENOTDIR;
		while (*p && *p != '/')
			p++;
		len = p - name;
		slash = (*p == '/');
		while (*p == '/')
			p++;
		if (!*p) {
			enum last_type type = LAST_NORM;

			if (len == 1 && name[0] == '.')
				type = LAST_DOT;
			else if (len == 2 && name[0] == '.' && name[1] == '.')
				type = LAST_DOTDOT;
			*out = (struct parent_walk){
				.dir = cur, .name = name, .len = len,
				.type = type, .trailing_slash = slash,
			};
			return 0;
		}
		if (len == 1 && name[0] == '.')
			continue;
		if (len == 2 && name[0] == '.' && name[1] == '.') {
			step_up(&cur, root);
			continue;
		}
		err = lookup_child_locked(cur.dentry, name, len, &child);
		if (err)
			return err;
		cur.dentry = child;
		follow_mounts(&cur);
	}
}

static bool is_ancestor(const struct dentry *anc, const struct dentry *desc)
{
	for (const struct dentry *cur = desc; cur; cur = cur->parent)
		if (cur == anc)
			return true;
	return false;
}

static int mkdir_locked(const struct path *start, const struct path *root,
			const char *path, unsigned int mode)
{
	struct parent_walk pw;
	struct dentry *child;
	struct inode *dir, *inode;
	int err = walk_parent_locked(start, root, path, &pw);

	if (err)
		return err;
	if (pw.type != LAST_NORM)
		return -EEXIST;
	dir = pw.dir.dentry->inode;
	err = lookup_child_locked(pw.dir.dentry, pw.name, pw.len, &child);
	if (!err)
		return -EEXIST;
	if (err != -ENOENT)
		return err;
	if (!dir->nlink)
		return -ENOENT;
	if (!dir->mkdir)
		return -EROFS;
	child = dentry_alloc(pw.name, pw.len);
	if (!child)
		return -ENOMEM;
	err = dir->mkdir(dir, pw.name, pw.len, mode & 07777U, &inode);
	if (err) {
		dentry_free_unattached(child);
		return err;
	}
	dentry_attach(pw.dir.dentry, child, inode);
	return 0;
}

int vfs_mkdir_path(const struct path *start, const struct path *root,
		   const char *path, unsigned int mode)
{
	unsigned long irq = spin_lock_irqsave(&fs_lock);
	int err = mkdir_locked(start, root, path, mode);

	spin_unlock_irqrestore(&fs_lock, irq);
	return err;
}

static int unlink_locked(const struct path *start, const struct path *root,
			 const char *path, int flags)
{
	struct parent_walk pw;
	struct dentry *child;
	struct inode *dir, *victim;
	int err;

	if (flags & ~AT_REMOVEDIR)
		return -EINVAL;
	err = walk_parent_locked(start, root, path, &pw);
	if (err)
		return err;
	if (pw.type == LAST_ROOT)
		return (flags & AT_REMOVEDIR) ? -EBUSY : -EISDIR;
	if (pw.type == LAST_DOT)
		return -EINVAL;
	if (pw.type == LAST_DOTDOT)
		return (flags & AT_REMOVEDIR) ? -ENOTEMPTY : -EISDIR;

	dir = pw.dir.dentry->inode;
	err = lookup_child_locked(pw.dir.dentry, pw.name, pw.len, &child);
	if (err)
		return err;
	victim = child->inode;
	if (flags & AT_REMOVEDIR) {
		if (!victim->lookup)
			return -ENOTDIR;
		if (child->mounted || child == pw.dir.mnt->root)
			return -EBUSY;
		if (!dir->rmdir)
			return -EROFS;
		if (!list_empty(&child->children))
			return -ENOTEMPTY;
		err = dir->rmdir(dir, pw.name, pw.len, victim);
	} else {
		if (victim->lookup)
			return -EISDIR;
		if (pw.trailing_slash)
			return -ENOTDIR;
		if (child->mounted)
			return -EBUSY;
		if (!dir->unlink)
			return -EROFS;
		err = dir->unlink(dir, pw.name, pw.len, victim);
	}
	if (err)
		return err;
	dentry_unhash_locked(child);
	inode_maybe_evict_locked(victim);
	return 0;
}

int vfs_unlink_path(const struct path *start, const struct path *root,
		    const char *path, int flags)
{
	unsigned long irq = spin_lock_irqsave(&fs_lock);
	int err = unlink_locked(start, root, path, flags);

	spin_unlock_irqrestore(&fs_lock, irq);
	return err;
}

static int rename_locked(const struct path *old_start, const char *old_path,
			 const struct path *new_start, const char *new_path,
			 const struct path *root, unsigned int flags)
{
	struct parent_walk old_pw, new_pw;
	struct dentry *old_dentry, *target_dentry = NULL;
	struct inode *old_dir, *new_dir, *source, *target = NULL;
	char *long_name = NULL;
	int err;

	if (flags & ~RENAME_NOREPLACE)
		return -EINVAL;

	//解析两个父目录，两个父目录必须要在同一个挂载
	err = walk_parent_locked(old_start, root, old_path, &old_pw);
	if (err)
		return err;
	err = walk_parent_locked(new_start, root, new_path, &new_pw);
	if (err)
		return err;
	if (old_pw.dir.mnt != new_pw.dir.mnt)
		return -EXDEV;
	if (old_pw.type == LAST_ROOT || new_pw.type == LAST_ROOT)
		return -EBUSY;
	if (old_pw.type != LAST_NORM || new_pw.type != LAST_NORM)
		return -EINVAL;

	old_dir = old_pw.dir.dentry->inode;
	new_dir = new_pw.dir.dentry->inode;
	err = lookup_child_locked(old_pw.dir.dentry, old_pw.name, old_pw.len, &old_dentry);
	if (err)
		return err;
	source = old_dentry->inode;
	if (!source->lookup && old_pw.trailing_slash)
		return -ENOTDIR;
	if (old_dentry->mounted || old_dentry == old_pw.dir.mnt->root)
		return -EBUSY;

	err = lookup_child_locked(new_pw.dir.dentry, new_pw.name, new_pw.len, &target_dentry);
	if (!err) {
		target = target_dentry->inode;
		if (flags & RENAME_NOREPLACE)
			return -EEXIST;
		if (!target->lookup && new_pw.trailing_slash)
			return -ENOTDIR;
		if (source == target)
			return 0;
		if (target_dentry->mounted || target_dentry == new_pw.dir.mnt->root)
			return -EBUSY;
		if (source->lookup && !target->lookup)
			return -ENOTDIR;
		if (!source->lookup && target->lookup)
			return -EISDIR;
		if (target->lookup) {
			if (is_ancestor(target_dentry, old_dentry) ||
			    !list_empty(&target_dentry->children))
				return -ENOTEMPTY;
		}
	} else if (err == -ENOENT) {
		if (!source->lookup && new_pw.trailing_slash)
			return -ENOTDIR;
		if (!new_dir->nlink)
			return -ENOENT;
	} else {
		return err;
	}

	//防目录环
	//防止`rename("/tmp/a", "/tmp/a/sub/b")` ——把目录搬进自己的子树会形成环
	if (source->lookup && is_ancestor(old_dentry, new_pw.dir.dentry))
		return -EINVAL;
	if (!old_dir->rename || old_dir->rename != new_dir->rename)
		return -EROFS;
	if (new_pw.len >= DNAME_INLINE_LEN) {
		long_name = kmalloc(new_pw.len + 1);
		if (!long_name)
			return -ENOMEM;
	}
	err = old_dir->rename(old_dir, old_pw.name, old_pw.len,
			      new_dir, new_pw.name, new_pw.len, source, target);
	if (err) {
		kfree(long_name);
		return err;
	}
	if (target_dentry)
		dentry_unhash_locked(target_dentry);
	if (target)
		inode_maybe_evict_locked(target);
	dentry_move_locked(old_dentry, new_pw.dir.dentry, new_pw.name, new_pw.len, long_name);
	return 0;
}

int vfs_rename_path(const struct path *old_start, const char *old_path,
		    const struct path *new_start, const char *new_path,
		    const struct path *root, unsigned int flags)
{
	unsigned long irq = spin_lock_irqsave(&fs_lock);
	int err = rename_locked(old_start, old_path, new_start, new_path, root, flags);

	spin_unlock_irqrestore(&fs_lock, irq);
	return err;
}

struct vfs_iter_wrap {
	struct dir_context ctx;
	const struct path *dir;
	struct dir_context *inner;
};

static bool vfs_iter_actor(struct dir_context *ctx, const char *name, size_t len,
			   size_t next_pos, u64 ino, unsigned char type)
{
	struct vfs_iter_wrap *wrap = container_of(ctx, struct vfs_iter_wrap, ctx);
	const struct path *dir = wrap->dir;

	if ((len == 1 && name[0] == '.') ||
	    (len == 2 && name[0] == '.' && name[1] == '.')) {
		type = DT_DIR;
	} else if (dir->mnt) {
		struct vfsmount *sub;

		list_for_each_entry(sub, &dir->mnt->mounts, child) {
			if (sub->mountpoint->parent == dir->dentry &&
			    sub->mountpoint->namelen == len &&
			    !memcmp(sub->mountpoint->name, name, len)) {
				type = DT_DIR;
				break;
			}
		}
	}
	wrap->inner->pos = ctx->pos;
	return wrap->inner->actor(wrap->inner, name, len, next_pos, ino, type);
}

int vfs_iterate(struct file *file, struct dir_context *ctx)
{
	struct vfs_iter_wrap wrap;
	unsigned long irq;
	int err;

	if (!file || !ctx || !ctx->actor)
		return -EINVAL;
	if (!file->inode || !file->inode->lookup || !file->inode->iterate)
		return -ENOTDIR;
	wrap = (struct vfs_iter_wrap){
		.ctx = { .pos = ctx->pos, .actor = vfs_iter_actor },
		.dir = &file->path,
		.inner = ctx,
	};
	irq = spin_lock_irqsave(&fs_lock);
	err = file->inode->iterate(file->inode, &wrap.ctx);
	ctx->pos = wrap.ctx.pos;
	spin_unlock_irqrestore(&fs_lock, irq);
	return err;
}

int vfs_open_flags(struct inode *root, const char *path, int flags, struct file *out)
{
	struct path tmp_root;
	unsigned long irq;
	int err;

	err = check_open_flags(flags, false);
	if (err)
		return err;
	if (!root || !out)
		return -EINVAL;
	if (!path || !*path)
		return -ENOENT;
	if (*path != '/')
		return -EINVAL;
	irq = spin_lock_irqsave(&fs_lock);
	if (vfs_root.mnt && root == vfs_root.dentry->inode) {
		err = open_locked(&vfs_root, &vfs_root, path, flags, false, out);
		goto out;
	}
	err = vfs_mount_root(root, NULL, &tmp_root);
	if (err)
		goto out;
	err = open_locked(&tmp_root, &tmp_root, path, flags, false, out);
	if (!err)
		path_put_locked(&out->path);
	umount_tree_locked(tmp_root.mnt);
out:
	spin_unlock_irqrestore(&fs_lock, irq);
	return err;
}

int vfs_open(struct inode *root, const char *path, struct file *out)
{
	return vfs_open_flags(root, path, O_RDONLY, out);
}

ssize_t vfs_read_at(const struct file *file, size_t offset, void *buf, size_t count)
{
	const struct inode *node = file->inode;
	unsigned long irq = spin_lock_irqsave(&fs_lock);
	ssize_t n = 0;

	if (file->access == O_WRONLY)
		n = -EBADF;
	else if (file->stream)
		n = -ESPIPE;
	else if (node->lookup)
		n = -EISDIR;
	else if (count) {
		size_t size = file->snapshot ? file->snapshot->size : node->size;

		if (offset < size) {
			if (count > size - offset)
				count = size - offset;
			if (file->snapshot) {
				memcpy(buf, file->snapshot->data + offset, count);
				n = count;
			} else {
				n = node->read(node, offset, buf, count);
			}
		}
	}
	spin_unlock_irqrestore(&fs_lock, irq);
	return n;
}

ssize_t vfs_write_at(struct file *file, size_t offset, const void *buf, size_t count)
{
	struct inode *node = file->inode;
	unsigned long irq = spin_lock_irqsave(&fs_lock);
	ssize_t n = 0;

	if (file->access == O_RDONLY)
		n = -EBADF;
	else if (file->stream)
		n = -ESPIPE;
	else if (node->lookup)
		n = -EISDIR;
	else if (count)
		n = node->write(node, offset, buf, count);
	spin_unlock_irqrestore(&fs_lock, irq);
	return n;
}

ssize_t vfs_file_write(struct file *file, size_t *pos, const void *buf, size_t count)
{
	struct inode *node = file->inode;
	unsigned long irq = spin_lock_irqsave(&fs_lock);
	size_t offset = (file->flags & O_APPEND) ? node->size : *pos;
	ssize_t n = 0;

	if (file->access == O_RDONLY)
		n = -EBADF;
	else if (file->stream)
		n = -ESPIPE;
	else if (node->lookup)
		n = -EISDIR;
	else if (count)
		n = node->write(node, offset, buf, count);
	if (n > 0)
		*pos = offset + (size_t)n;
	spin_unlock_irqrestore(&fs_lock, irq);
	return n;
}

static void stat_inode_locked(unsigned long dev, const struct inode *node, struct minux_stat *out)
{
	*out = (struct minux_stat){
		.st_dev = dev,
		.st_ino = node->ino,
		.st_mode = node->mode,
		.st_nlink = node->nlink,
		.st_size = (long)node->size,
		.st_blksize = PAGE_SIZE,
		.st_blocks = S_ISREG(node->mode)
			? (long)((node->size + BLK_SECTOR_SIZE - 1) / BLK_SECTOR_SIZE)
			: 0,
	};
	if (node->getattr)
		node->getattr(node, out);
}

void vfs_stat_path(const struct path *path, struct minux_stat *out)
{
	unsigned long irq = spin_lock_irqsave(&fs_lock);

	stat_inode_locked(path->mnt ? path->mnt->dev : 0, path->dentry->inode, out);
	spin_unlock_irqrestore(&fs_lock, irq);
}

int vfs_stat_file(struct file *file, struct minux_stat *out)
{
	if (!file || !out)
		return -EINVAL;
	if (file->inode) {
		unsigned long irq = spin_lock_irqsave(&fs_lock);

		stat_inode_locked(file->path.mnt ? file->path.mnt->dev : 0, file->inode, out);
		if (file->snapshot)
			out->st_size = file->snapshot->size;
		spin_unlock_irqrestore(&fs_lock, irq);
		return 0;
	}
	if (file->stream && file->stream->stat) {
		file->stream->stat(file, out);
		return 0;
	}
	return -EINVAL;
}

size_t vfs_inode_size(const struct inode *node)
{
	unsigned long irq = spin_lock_irqsave(&fs_lock);
	size_t size = node->size;

	spin_unlock_irqrestore(&fs_lock, irq);
	return size;
}
