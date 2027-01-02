#include <minux/container_of.h>
#include <minux/errno.h>
#include <minux/fs.h>
#include <minux/slab.h>
#include "internal.h"

struct mxfs_inode {
	struct inode vfs_inode;
	struct mxfs *fs;
	struct mxfs_inode *next;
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

static int lookup(const struct inode *dir, const char *name, size_t len, struct inode **out);
static int create(struct inode *dir, const char *name, size_t len, struct inode **out,
		  bool *created);

static struct inode *init_node(struct mxfs *fs, struct mxfs_inode *node, u64 parent,
			       u64 ino, const struct mxfs_disk_inode *disk)
{
	struct inode *inode = &node->vfs_inode;

	node->fs = fs;
	node->parent = parent;
	node->next = fs->nodes;
	fs->nodes = node;
	inode->ino = ino;
	inode->mode = disk->mode;
	inode->size = disk->size;
	inode->nlink = disk->nlink;
	if (S_ISDIR(disk->mode)) {
		inode->lookup = lookup;
		inode->create = create;
		inode->iterate = iterate;
	} else {
		inode->read = read_file;
		inode->write = write_file;
	}
	return inode;
}

static int resolve(const struct inode *dir, const char *name, size_t len, bool may_create,
		   struct mxfs_entry *entry, struct inode **out)
{
	struct mxfs *fs = mxfs_node(dir)->fs;
	struct mxfs_inode *node = kzalloc(sizeof(*node));
	int err;

	if (!node)
		return -ENOMEM;
	err = mxfs_dir_open_locked(fs, dir->ino, name, len, may_create, entry);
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

	return resolve(dir, name, len, false, &entry, out);
}

static int create(struct inode *dir, const char *name, size_t len, struct inode **out,
		  bool *created)
{
	struct mxfs_entry entry;
	int err = resolve(dir, name, len, true, &entry, out);

	if (!err) {
		*created = entry.created;
		if (entry.dir_size != dir->size)
			vfs_publish_size(dir, entry.dir_size);
	}
	return err;
}

/* dentry 已全部摘除，挂载没有使用者；只释放内存，不删除盘上的对象。 */
static void release_mount(struct inode *root)
{
	struct mxfs *fs = mxfs_node(root)->fs;

	while (fs->nodes) {
		struct mxfs_inode *node = fs->nodes;

		fs->nodes = node->next;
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
	err = vfs_mount_with_lock(mountpoint, root, release_mount, &fs->lock);
	if (err)
		release_mount(root);
	return err;
fail:
	mxfs_destroy(fs);
	return err;
}
