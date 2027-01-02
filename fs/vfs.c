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
#include <minux/task.h>
#include "dcache.h"
#include "file_io.h"

/* 嵌套顺序 pos_lock -> mnt->op_lock -> fs_lock。
 * fs_lock 保护名字空间、引用、公开的 inode 元数据及不睡眠的内存文件系统。 */
static struct spinlock fs_lock = SPINLOCK_INIT;
static unsigned long next_vfs_dev = VFS_PIPE_DEV;

struct path vfs_root;
struct inode *root_inode;

static void path_get_locked(const struct path *path)
{
	if (path && path->mnt && path->dentry) {
		path->mnt->users++;
		dentry_get_locked(path->dentry);
		if (path->dentry->inode)
			path->dentry->inode->open_refs++;
	}
}

/* 单核上关中断维护计数，包括等待实例锁的时间。关机须先排空可抢占的
 * 磁盘操作，之后遍历任务表期间不能从回收路径重新打开中断。 */
static unsigned int active_ops;
static bool shutting_down;

void vfs_shutdown_begin(void)
{
	shutting_down = true;
	while (active_ops)
		schedule();
}

static unsigned long op_begin(struct mutex *lock)
{
	unsigned long irq = arch_local_irq_save();

	active_ops++;
	if (!shutting_down)
		arch_local_irq_enable();
	mutex_lock(lock);
	return irq;
}

static void op_end(struct mutex *lock, unsigned long irq)
{
	arch_local_irq_save();
	mutex_unlock(lock);
	active_ops--;
	arch_local_irq_restore(irq);
}

static bool mount_failed(const struct vfsmount *mnt)
{
	return mnt && mnt->failed && *mnt->failed;
}

/* 回调期间由实例锁保护名字，允许单核上的其他任务运行。 */
static void unlock_for_disk_io(void)
{
	spin_unlock_irqrestore(&fs_lock, 0);
	if (!shutting_down)
		arch_local_irq_enable();
}

/* fs_lock 内接管的 dentry 已无其他引用，复用其 sibling 链，无需分配。
 * unlink/rmdir 直接沿用实例锁，最后一次 close 或离开 cwd 时才单独取锁。 */
static int evict_disk_locked(struct vfsmount *mnt, struct list_head *dead, bool held)
{
	struct dentry *d, *next;
	int err;

	if (held) {
		unlock_for_disk_io();
	} else {
		spin_unlock_irqrestore(&fs_lock, 0);
		op_begin(mnt->op_lock);
	}
	list_for_each_entry_safe(d, next, dead, sibling) {
		list_del(&d->sibling);
		d->inode->evict(d->inode);
		dentry_free_unattached(d);
	}
	err = mount_failed(mnt) ? -EIO : 0;
	if (!held)
		op_end(mnt->op_lock, 0);
	spin_lock_irqsave(&fs_lock);
	return err;
}

/* 路径的挂载引用一直保留到全部回收结束。 */
static int drop_path_locked(struct path *path, bool held)
{
	if (!path || !path->dentry)
		return 0;
	struct vfsmount *mnt = path->mnt;
	struct inode *node = path->dentry->inode;
	struct dentry *dentry = path->dentry;
	int err = 0;

	*path = (struct path){ 0 };
	BUG_ON(!mnt->users);
	/* 内存文件系统仍由路径的 inode 引用保护 dentry_put。 */
	if (!mnt->op_lock)
		dentry_put_locked(dentry);
	if (node) {
		BUG_ON(!node->open_refs);
		node->open_refs--;
	}
	if (mnt->op_lock) {
		LIST_HEAD(dead);

		dentry_put_collect_locked(dentry, &dead);
		if (!list_empty(&dead))
			err = evict_disk_locked(mnt, &dead, held);
	} else {
		inode_maybe_evict_locked(node);
	}
	mnt->users--;
	return err;
}

static void path_put_locked(struct path *path)
{
	drop_path_locked(path, false);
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
	return vfs_mount_with_lock(mountpoint, root, NULL, release, NULL, NULL);
}

int vfs_mount_with_lock(const struct path *mountpoint, struct inode *root,
			int (*sync)(struct inode *), void (*release)(struct inode *),
			struct mutex *lock, const bool *failed)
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
	mnt->op_lock = lock;
	mnt->failed = failed;
	mnt->sync = sync;
	mnt->parent = mountpoint->mnt;
	mnt->mountpoint = dentry_get_locked(mountpoint->dentry);
	mountpoint->dentry->mounted++;
	list_add_tail(&mnt->child, &mountpoint->mnt->mounts);
	spin_unlock_irqrestore(&fs_lock, irq);
	return 0;
}

static struct vfsmount *next_mount_locked(struct vfsmount *top, struct vfsmount *cur)
{
	if (!list_empty(&cur->mounts))
		return list_first_entry(&cur->mounts, struct vfsmount, child);
	while (cur != top) {
		if (cur->child.next != &cur->parent->mounts)
			return list_entry(cur->child.next, struct vfsmount, child);
		cur = cur->parent;
	}
	return NULL;
}

int vfs_sync_all(void)
{
	unsigned long irq = spin_lock_irqsave(&fs_lock);
	struct vfsmount *top = vfs_root.mnt;
	int ret = 0;

	if (!top) {
		spin_unlock_irqrestore(&fs_lock, irq);
		return 0;
	}
	top->users++;
	for (struct vfsmount *mnt = top; mnt; mnt = next_mount_locked(top, mnt)) {
		unsigned long op_irq = 0;
		int err;

		if (!mnt->sync)
			continue;
		mnt->users++;
		spin_unlock_irqrestore(&fs_lock, irq);
		if (mnt->op_lock)
			op_irq = op_begin(mnt->op_lock);
		err = mnt->sync(mnt->root->inode);
		if (mnt->op_lock)
			op_end(mnt->op_lock, op_irq);
		if (err && !ret)
			ret = err;
		irq = spin_lock_irqsave(&fs_lock);
		BUG_ON(!mnt->users);
		mnt->users--;
	}
	BUG_ON(!top->users);
	top->users--;
	spin_unlock_irqrestore(&fs_lock, irq);
	return ret;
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

		/* 仅销毁静止的私有树，禁止动态卸载。 */
		BUG_ON(mnt->users);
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

	follow_mounts(&path);
	dentry_invalidate_child_locked(path.dentry, name, len);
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

/* 单核下关中断交接两把锁。解锁不调度，返回的 child 在调用者拿稳引用前
 * 不会被其他任务摘除。等待实例锁时保留的路径到这里才归还。 */
static void disk_end_locked(struct path path)
{
	struct mutex *lock = path.mnt->op_lock;

	drop_path_locked(&path, true);
	spin_unlock_irqrestore(&fs_lock, 0);
	op_end(lock, 0);
	spin_lock_irqsave(&fs_lock);
}

/* 等待实例锁前固定路径。返回时同时持有两把锁，fs_lock 仍由上层恢复中断。 */
static int disk_begin_locked(struct path path)
{
	struct vfsmount *mnt = path.mnt;
	int err = 0;

	if (shutting_down)
		return -EBUSY;
	path_get_locked(&path);
	spin_unlock_irqrestore(&fs_lock, 0);
	op_begin(mnt->op_lock);
	spin_lock_irqsave(&fs_lock);
	if (shutting_down)
		err = -EBUSY;
	else if (mount_failed(mnt))
		err = -EIO;
	else if (!path.dentry->hashed || path.dentry->mounted || !path.dentry->inode->nlink)
		err = -ENOENT;
	if (err)
		disk_end_locked(path);
	return err;
}

/* 由实例锁串行化缓存重查、磁盘查找/创建与发布。返回的 child 由 fs_lock 保护。 */
static int resolve_disk_locked(struct path parent, const char *name, size_t len,
			       unsigned int mode, struct dentry **out, bool *created)
{
	struct inode *dir = parent.dentry->inode, *inode;
	struct dentry *child = dentry_find_cached(parent.dentry, name, len);
	int err;

	if (child) {
		if (S_ISDIR(mode))
			return -EEXIST;
		*out = child;
		return 0;
	}
	child = dentry_alloc(name, len);
	if (!child)
		return -ENOMEM;
	unlock_for_disk_io();
	if (S_ISDIR(mode))
		err = dir->mkdir(dir, name, len, mode & 07777U, &inode);
	else if (S_ISREG(mode) && dir->create)
		err = dir->create(dir, name, len, &inode, created);
	else
		err = dir->lookup(dir, name, len, &inode);
	spin_lock_irqsave(&fs_lock);
	if (err) {
		dentry_free_unattached(child);
		return err;
	}
	if (S_ISDIR(mode))
		dir->nlink++;
	dentry_attach_locked(parent.dentry, child, inode);
	*out = child;
	return 0;
}

static int lookup_disk_locked(struct path parent, const char *name, size_t len,
			      bool create, struct dentry **out, bool *created)
{
	int err = disk_begin_locked(parent);

	if (err)
		return err;
	err = resolve_disk_locked(parent, name, len, create ? S_IFREG : 0, out, created);
	disk_end_locked(parent);
	return err;
}

static int walk_locked(const struct path *start, const struct path *root,
		       const char *path, int flags, struct path *out, bool *created)
{
	struct path cur;
	const char *p = path;

	if (shutting_down)
		return -EBUSY;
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

		bool made = false;
		bool create = !*p && (flags & O_CREAT);

		if (cur.mnt->op_lock)
			err = lookup_disk_locked(cur, name, len, create, &child, &made);
		else
			err = dentry_lookup_locked(cur.dentry, name, len, &child);
		if (!cur.mnt->op_lock && err == -ENOENT && create) {
			struct inode *inode;

			if (!dir->nlink)
				return -ENOENT;
			if (!dir->create)
				return -EROFS;
			child = dentry_alloc(name, len);
			if (!child)
				return -ENOMEM;
			err = dir->create(dir, name, len, &inode, &made);
			if (err) {
				dentry_free_unattached(child);
				return err;
			}
			dentry_attach_locked(cur.dentry, child, inode);
		}
		if (!err && made) {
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
	if (mount_failed(cur.mnt))
		return -EIO;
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

int vfs_walk_get(const struct path *start, const struct path *root, const char *name,
		 int flags, struct path *out)
{
	unsigned long irq = spin_lock_irqsave(&fs_lock);
	int err = walk_locked(start, root, name, flags, out, NULL);

	if (!err)
		path_get_locked(out);
	spin_unlock_irqrestore(&fs_lock, irq);
	return err;
}

void vfs_path_put(struct path *path)
{
	unsigned long irq = spin_lock_irqsave(&fs_lock);

	path_put_locked(path);
	spin_unlock_irqrestore(&fs_lock, irq);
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
		mutex_init(&out->pos_lock);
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
		if (resolved.mnt->op_lock) {
			err = disk_begin_locked(resolved);
			if (err)
				return err;
			unlock_for_disk_io();
			err = node->truncate(node);
			spin_lock_irqsave(&fs_lock);
			disk_end_locked(resolved);
		} else {
			err = node->truncate(node);
		}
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
	mutex_init(&out->pos_lock);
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
	if (node) {
		BUG_ON(!node->open_refs);
		node->open_refs--;
		inode_maybe_evict_locked(node);
	}
	path_put_locked(&file->path);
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
			      const char *path, struct parent_walk *out, bool allow_disk)
{
	struct path cur;
	const char *p = path;

	if (shutting_down)
		return -EBUSY;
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
		if (cur.mnt->op_lock) {
			if (!allow_disk)
				return -EROFS;
			err = lookup_disk_locked(cur, name, len, false, &child, NULL);
		} else {
			err = dentry_lookup_locked(cur.dentry, name, len, &child);
		}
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
	int err = walk_parent_locked(start, root, path, &pw, true);

	if (err)
		return err;
	if (pw.type != LAST_NORM)
		return -EEXIST;
	dir = pw.dir.dentry->inode;
	mode &= 07777U;
	if (pw.dir.mnt->op_lock) {
		if (!dir->mkdir)
			return -EROFS;
		err = disk_begin_locked(pw.dir);
		if (err)
			return err;
		err = resolve_disk_locked(pw.dir, pw.name, pw.len, S_IFDIR | mode, &child, NULL);
		disk_end_locked(pw.dir);
		return err;
	}
	err = dentry_lookup_locked(pw.dir.dentry, pw.name, pw.len, &child);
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
	err = dir->mkdir(dir, pw.name, pw.len, mode, &inode);
	if (err) {
		dentry_free_unattached(child);
		return err;
	}
	dentry_attach_locked(pw.dir.dentry, child, inode);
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
	err = walk_parent_locked(start, root, path, &pw, true);
	if (err)
		return err;
	if (pw.type == LAST_ROOT)
		return (flags & AT_REMOVEDIR) ? -EBUSY : -EISDIR;
	if (pw.type == LAST_DOT)
		return -EINVAL;
	if (pw.type == LAST_DOTDOT)
		return (flags & AT_REMOVEDIR) ? -ENOTEMPTY : -EISDIR;

	dir = pw.dir.dentry->inode;
	bool disk = pw.dir.mnt->op_lock != NULL;
	struct path target = { 0 };

	if (disk) {
		/* 取得实例锁后才选择目标，同一把锁一直持有到摘除名字。 */
		err = disk_begin_locked(pw.dir);
		if (err)
			return err;
		err = resolve_disk_locked(pw.dir, pw.name, pw.len, 0, &child, NULL);
	} else {
		err = dentry_lookup_locked(pw.dir.dentry, pw.name, pw.len, &child);
	}
	if (err)
		goto out;
	victim = child->inode;
	bool rmdir = flags & AT_REMOVEDIR;

	if (!rmdir && victim->lookup)
		err = -EISDIR;
	else if (!victim->lookup && (rmdir || pw.trailing_slash))
		err = -ENOTDIR;
	else if (child->mounted || child == pw.dir.mnt->root)
		err = -EBUSY;
	else if (!(rmdir ? dir->rmdir : dir->unlink))
		err = -EROFS;
	else if (rmdir && !disk && !list_empty(&child->children))
		err = -ENOTEMPTY;
	if (err)
		goto out;

	if (disk) {
		target = (struct path){ pw.dir.mnt, child };
		path_get_locked(&target);
		unlock_for_disk_io();
	}
	err = (rmdir ? dir->rmdir : dir->unlink)(dir, pw.name, pw.len, victim);
	if (disk)
		spin_lock_irqsave(&fs_lock);
	if (err)
		goto out;
	if (disk) {
		victim->nlink -= rmdir ? 2 : 1;
		if (rmdir)
			dir->nlink--;
	}
	dentry_unhash_locked(child);
	if (!disk)
		inode_maybe_evict_locked(victim);
out:
	if (disk) {
		int release = drop_path_locked(&target, true);

		disk_end_locked(pw.dir);
		if (!err)
			err = release;
	}
	return err;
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
	err = walk_parent_locked(old_start, root, old_path, &old_pw, false);
	if (err)
		return err;
	err = walk_parent_locked(new_start, root, new_path, &new_pw, false);
	if (err)
		return err;
	if (old_pw.dir.mnt != new_pw.dir.mnt)
		return -EXDEV;
	if (old_pw.type == LAST_ROOT || new_pw.type == LAST_ROOT)
		return -EBUSY;
	if (old_pw.type != LAST_NORM || new_pw.type != LAST_NORM)
		return -EINVAL;

	if (old_pw.dir.mnt->op_lock)
		return -EROFS;
	old_dir = old_pw.dir.dentry->inode;
	new_dir = new_pw.dir.dentry->inode;
	err = dentry_lookup_locked(old_pw.dir.dentry, old_pw.name, old_pw.len, &old_dentry);
	if (err)
		return err;
	source = old_dentry->inode;
	if (!source->lookup && old_pw.trailing_slash)
		return -ENOTDIR;
	if (old_dentry->mounted || old_dentry == old_pw.dir.mnt->root)
		return -EBUSY;

	err = dentry_lookup_locked(new_pw.dir.dentry, new_pw.name, new_pw.len, &target_dentry);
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

static struct mutex *file_op_lock(const struct file *file)
{
	return file->path.mnt ? file->path.mnt->op_lock : NULL;
}

int vfs_io_begin(const struct file *file, unsigned long *irq)
{
	struct mutex *lock = file_op_lock(file);
	unsigned long flags = arch_local_irq_save();

	if (shutting_down) {
		arch_local_irq_restore(flags);
		return -EBUSY;
	}
	if (!lock) {
		*irq = 0;
		arch_local_irq_restore(flags);
		return 0;
	}
	active_ops++;
	arch_local_irq_enable();
	mutex_lock(lock);
	*irq = flags;
	return 0;
}

void vfs_io_end(const struct file *file, unsigned long irq)
{
	struct mutex *lock = file_op_lock(file);

	if (lock)
		op_end(lock, irq);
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
		unsigned long irq = dir->mnt->op_lock ? spin_lock_irqsave(&fs_lock) : 0;

		list_for_each_entry(sub, &dir->mnt->mounts, child) {
			if (sub->mountpoint->parent == dir->dentry &&
			    sub->mountpoint->namelen == len &&
			    !memcmp(sub->mountpoint->name, name, len)) {
				type = DT_DIR;
				break;
			}
		}
		if (dir->mnt->op_lock)
			spin_unlock_irqrestore(&fs_lock, irq);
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
	if (file_op_lock(file)) {
		err = vfs_io_begin(file, &irq);
		if (err)
			return err;
		err = file->inode->iterate(file->inode, &wrap.ctx);
		vfs_io_end(file, irq);
	} else {
		irq = spin_lock_irqsave(&fs_lock);
		err = shutting_down ? -EBUSY : file->inode->iterate(file->inode, &wrap.ctx);
		spin_unlock_irqrestore(&fs_lock, irq);
	}
	ctx->pos = wrap.ctx.pos;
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

ssize_t vfs_read_chunk(const struct file *file, size_t offset, void *buf, size_t count)
{
	const struct inode *node = file->inode;
	unsigned long irq = file_op_lock(file) ? 0 : spin_lock_irqsave(&fs_lock);
	ssize_t n = 0;

	if (file->access == O_WRONLY)
		n = -EBADF;
	else if (file->stream)
		n = -ESPIPE;
	else if (node->lookup)
		n = -EISDIR;
	else if (count && file_op_lock(file))
		n = node->read(node, offset, buf, count);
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
	if (!file_op_lock(file))
		spin_unlock_irqrestore(&fs_lock, irq);
	return n;
}

static ssize_t write_chunk(struct file *file, size_t *pos, const void *buf, size_t count,
			   bool append)
{
	struct inode *node = file->inode;
	unsigned long irq = file_op_lock(file) ? 0 : spin_lock_irqsave(&fs_lock);
	size_t offset = append ? node->size : *pos;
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
	if (!file_op_lock(file))
		spin_unlock_irqrestore(&fs_lock, irq);
	return n;
}

ssize_t vfs_write_chunk(struct file *file, size_t *pos, const void *buf, size_t count)
{
	return write_chunk(file, pos, buf, count, file->flags & O_APPEND);
}

ssize_t vfs_read_at(const struct file *file, size_t offset, void *buf, size_t count)
{
	unsigned long irq;
	int err = vfs_io_begin(file, &irq);
	ssize_t n;

	if (err)
		return err;
	n = vfs_read_chunk(file, offset, buf, count);
	vfs_io_end(file, irq);
	return n;
}

ssize_t vfs_write_at(struct file *file, size_t offset, const void *buf, size_t count)
{
	unsigned long irq;
	int err = vfs_io_begin(file, &irq);
	ssize_t n;

	if (err)
		return err;
	n = write_chunk(file, &offset, buf, count, false);
	vfs_io_end(file, irq);
	return n;
}

ssize_t vfs_file_write(struct file *file, size_t *pos, const void *buf, size_t count)
{
	unsigned long irq;
	int err = vfs_io_begin(file, &irq);
	ssize_t n;

	if (err)
		return err;
	n = vfs_write_chunk(file, pos, buf, count);
	vfs_io_end(file, irq);
	return n;
}

void vfs_publish_size(struct inode *node, size_t size)
{
	unsigned long irq = spin_lock_irqsave(&fs_lock);

	node->size = size;
	spin_unlock_irqrestore(&fs_lock, irq);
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

int vfs_stat_path(const struct path *path, struct minux_stat *out)
{
	unsigned long irq = spin_lock_irqsave(&fs_lock);
	int err = mount_failed(path->mnt) ? -EIO : 0;

	if (!err)
		stat_inode_locked(path->mnt ? path->mnt->dev : 0, path->dentry->inode, out);
	spin_unlock_irqrestore(&fs_lock, irq);
	return err;
}

int vfs_stat_file(struct file *file, struct minux_stat *out)
{
	if (!file || !out)
		return -EINVAL;
	if (file->inode) {
		unsigned long irq = spin_lock_irqsave(&fs_lock);

		if (mount_failed(file->path.mnt)) {
			spin_unlock_irqrestore(&fs_lock, irq);
			return -EIO;
		}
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
