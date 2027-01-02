#include <minux/container_of.h>
#include <minux/errno.h>
#include <minux/fs.h>
#include <minux/slab.h>
#include <minux/printk.h>
#include "internal.h"

struct mxfs_inode {
	struct inode vfs_inode;
	struct mxfs *fs;
	struct list_head link;
	u64 parent;
};

static struct mxfs_inode *mxfs_node(const struct inode *inode)
{
	return container_of(inode, struct mxfs_inode, vfs_inode);
}

/* VFS 已持实例锁，保持公开的按编号接口仍可独立加锁。 */
static ssize_t read_file(const struct inode *node, size_t offset, void *buf, size_t count)
{
	return mxfs_file_io_locked(mxfs_node(node)->fs, node->ino, offset, buf, NULL, count);
}

static ssize_t write_file(struct inode *node, size_t offset, const void *buf, size_t count)
{
	ssize_t n = mxfs_file_io_locked(mxfs_node(node)->fs, node->ino, offset, NULL, buf, count);

	if (n > 0 && offset + (size_t)n > node->size)
		vfs_publish_size(node, offset + (size_t)n);
	return n;
}

static int iterate(const struct inode *dir, struct dir_context *ctx)
{
	struct mxfs_inode *node = mxfs_node(dir);

	return mxfs_dir_iterate_locked(node->fs, dir->ino, node->parent, ctx);
}

static int truncate_file(struct inode *inode)
{
	int err = mxfs_truncate_locked(mxfs_node(inode)->fs, inode->ino, false);

	if (!err)
		vfs_publish_size(inode, 0);
	return err;
}

/* 最后一个 dentry 已由 VFS 独占接管。即使磁盘冻结也必须归还内存。 */
static void evict(struct inode *inode)
{
	struct mxfs_inode *node = mxfs_node(inode);
	struct mxfs *fs = node->fs;
	int err = mxfs_truncate_locked(fs, inode->ino, true);

	if (err) {
		fs->failed = true;
		pr_err("mxfs: cannot reclaim inode %lu (%d), filesystem frozen\n",
		       (unsigned long)inode->ino, err);
	}
	list_del(&node->link);
	kfree(node);
}

static int remove_entry(struct inode *dir, const char *name, size_t len, struct inode *target)
{
	return mxfs_dir_remove_locked(mxfs_node(dir)->fs, dir->ino, name, len,
				      target->ino, S_ISDIR(target->mode));
}

static struct inode *init_node(struct mxfs *fs, struct mxfs_inode *node, u64 parent,
			       u64 ino, const struct mxfs_disk_inode *disk);

static int resolve(const struct inode *dir, const char *name, size_t len, u32 mode,
		   struct mxfs_entry *entry, struct inode **out)
{
	struct mxfs *fs = mxfs_node(dir)->fs;
	struct mxfs_inode *node = kzalloc(sizeof(*node));
	int err;

	if (!node)
		return -ENOMEM;
	err = mxfs_dir_open_locked(fs, dir->ino, name, len, mode, entry);
	if (err) {
		kfree(node);
		return err;
	}
	*out = init_node(fs, node, dir->ino, entry->ino, &entry->inode);
	return 0;
}

static int lookup(const struct inode *dir, const char *name, size_t len, struct inode **out)
{
	struct mxfs_entry entry;

	return resolve(dir, name, len, 0, &entry, out);
}

static int create(struct inode *dir, const char *name, size_t len, struct inode **out,
		  bool *created)
{
	struct mxfs_entry entry;
	int err = resolve(dir, name, len, MXFS_MODE_REG | 0644, &entry, out);

	if (!err) {
		*created = entry.created;
		if (entry.dir_size != dir->size)
			vfs_publish_size(dir, entry.dir_size);
	}
	return err;
}

static int make_dir(struct inode *dir, const char *name, size_t len, unsigned int mode,
		    struct inode **out)
{
	struct mxfs_entry entry;
	int err = resolve(dir, name, len, MXFS_MODE_DIR | mode, &entry, out);

	if (!err && entry.dir_size != dir->size)
		vfs_publish_size(dir, entry.dir_size);
	return err;
}

static struct inode *init_node(struct mxfs *fs, struct mxfs_inode *node, u64 parent,
			       u64 ino, const struct mxfs_disk_inode *disk)
{
	struct inode *inode = &node->vfs_inode;

	node->fs = fs;
	node->parent = parent;
	list_add(&node->link, &fs->nodes);
	inode->ino = ino;
	inode->mode = disk->mode;
	inode->size = disk->size;
	inode->nlink = disk->nlink;
	inode->evict = evict;
	if (S_ISDIR(disk->mode)) {
		inode->lookup = lookup;
		inode->create = create;
		inode->mkdir = make_dir;
		inode->unlink = remove_entry;
		inode->rmdir = remove_entry;
		inode->iterate = iterate;
	} else {
		inode->read = read_file;
		inode->write = write_file;
		inode->truncate = truncate_file;
	}
	return inode;
}

static int sync_mount(struct inode *root)
{
	int err = mxfs_sync_locked(mxfs_node(root)->fs);

	if (err)
		pr_err("mxfs: filesystem sync failed (%d)\n", err);
	return err;
}

/* dentry 已全部摘除，挂载没有使用者；只释放内存，不删除盘上的对象。 */
static void release_mount(struct inode *root)
{
	struct mxfs *fs = mxfs_node(root)->fs;
	struct mxfs_inode *node, *next;

	list_for_each_entry_safe(node, next, &fs->nodes, link) {
		list_del(&node->link);
		kfree(node);
	}
	mxfs_destroy(fs);
}

int mxfs_mount(struct block_device *dev, const struct path *mountpoint)
{
	struct mxfs_disk_inode disk;
	struct mxfs_inode *node;
	struct mxfs *fs;
	struct inode *root;
	int err = mxfs_init(dev, &fs);

	if (err)
		return err;
	err = mxfs_dir_root(fs, &disk);
	if (err)
		goto fail;
	node = kzalloc(sizeof(*node));
	if (!node) {
		err = -ENOMEM;
		goto fail;
	}
	root = init_node(fs, node, MXFS_ROOT_INO, MXFS_ROOT_INO, &disk);
	err = vfs_mount_with_lock(mountpoint, root, sync_mount, release_mount,
				  &fs->lock, &fs->failed);
	if (err)
		release_mount(root);
	return err;
fail:
	mxfs_destroy(fs);
	return err;
}
