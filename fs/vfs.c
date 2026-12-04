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

static struct dentry *dentry_alloc(const char *name, size_t len)
{
	struct dentry *dentry = kzalloc(sizeof(*dentry) + len + 1);

	if (!dentry)
		return NULL;
	INIT_LIST_HEAD(&dentry->children);
	INIT_LIST_HEAD(&dentry->sibling);
	dentry->namelen = len;
	if (len)
		memcpy(dentry->name, name, len);
	return dentry;
}

static void dentry_attach(struct dentry *parent, struct dentry *dentry, struct inode *inode)
{
	dentry->inode = inode;
	dentry->parent = parent;
	list_add_tail(&dentry->sibling, &parent->children);
}

static struct dentry *dentry_find_cached(const struct dentry *dir, const char *name, size_t len)
{
	struct dentry *child;

	list_for_each_entry(child, &dir->children, sibling)
		if (child->namelen == len && !memcmp(child->name, name, len))
			return child;
	return NULL;
}

static void dentry_free_tree(struct dentry *root)
{
	struct dentry *node = root;

	while (node) {
		if (!list_empty(&node->children)) {
			node = list_first_entry(&node->children, struct dentry, sibling);
			continue;
		}
		struct dentry *parent = (node == root) ? NULL : node->parent;

		if (!list_empty(&node->sibling))
			list_del(&node->sibling);
		kfree(node);
		node = parent;
	}
}

static struct vfsmount *alloc_vfsmount(struct inode *root, void (*release)(struct inode *))
{
	struct vfsmount *mnt = kzalloc(sizeof(*mnt));
	struct dentry *droot = dentry_alloc(NULL, 0);

	if (!mnt || !droot) {
		kfree(droot);
		kfree(mnt);
		return NULL;
	}
	droot->inode = root;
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
	mnt = alloc_vfsmount(root, release);
	if (!mnt)
		return -ENOMEM;

	irq = spin_lock_irqsave(&fs_lock);
	list_for_each_entry(sub, &mountpoint->mnt->mounts, child) {
		if (sub->mountpoint == mountpoint->dentry) {
			spin_unlock_irqrestore(&fs_lock, irq);
			dentry_free_tree(mnt->root);
			kfree(mnt);
			return -EEXIST;
		}
	}
	mnt->parent = mountpoint->mnt;
	mnt->mountpoint = mountpoint->dentry;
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
		}
		dentry_free_tree(mnt->root);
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

	if (root && root->mnt && root->dentry) {
		vfs_root = *root;
		root_inode = root->dentry->inode;
	} else {
		vfs_root = (struct path){ 0 };
		root_inode = NULL;
	}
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

		child = dentry_find_cached(cur.dentry, name, len);
		if (!child) {
			struct inode *inode;
			int err = dir->lookup(dir, name, len, &inode);

			if (err == -ENOENT && !*p && (flags & O_CREAT)) {
				if (!dir->create)
					return -EROFS;
				child = dentry_alloc(name, len);
				if (!child)
					return -ENOMEM;
				err = dir->create(dir, name, len, &inode);
				if (err) {
					kfree(child);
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
			if (inode->lookup) {
				for (const struct dentry *anc = cur.dentry; anc; anc = anc->parent)
					if (anc->inode == inode)
						return -EIO;
			}
			child = dentry_alloc(name, len);
			if (!child)
				return -ENOMEM;
			dentry_attach(cur.dentry, child, inode);
		}
		cur.dentry = child;
		follow_mounts(&cur);
	}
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
	if (path->dentry == root->dentry && path->mnt == root->mnt) {
		if (size < 2)
			return -ERANGE;
		buf[0] = '/';
		buf[1] = '\0';
		return 1;
	}

	cur = *path;
	while (cur.dentry != root->dentry || cur.mnt != root->mnt) {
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
	if (!err)
		*out = resolved.dentry->inode;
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
	int allowed = O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC | O_APPEND |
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
		*out = (struct file){
			.path = resolved, .inode = node, .access = O_RDONLY,
			.flags = flags & (O_ACCMODE | O_APPEND), .refs = 1,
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
	*out = (struct file){
		.path = resolved, .inode = node, .stream = node->stream,
		.access = access, .flags = flags & (O_ACCMODE | O_APPEND), .refs = 1,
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
		out->path = (struct path){ 0 };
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
	else if (count && offset < node->size) {
		if (count > node->size - offset)
			count = node->size - offset;
		n = node->read(node, offset, buf, count);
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
