#include <minux/container_of.h>
#include <minux/errno.h>
#include <minux/ramfs.h>
#include <minux/limits.h>
#include <minux/slab.h>
#include <minux/string.h>
#include "ramfs_internal.h"

#define RAMFS_INLINE_NAME 32

struct ramfs_node {
	struct inode inode;
	struct ramfs_node *parent, *children, *next;
	char *name;
	size_t namelen;
	size_t cookie;				/* 目录内单调递增序号（>=2），保证边删边枚举不漏项。 */
	const u8 *archive_data;			/* 内嵌 cpio 归档中的原始只读数据。 */
	u8 *storage;				/* 首次写入或新建文件分配的可写内存。 */
	size_t capacity;			/* storage 已分配容量。 */
	char iname[RAMFS_INLINE_NAME];
};

static u64 next_ramfs_ino;
static size_t next_ramfs_cookie = 1;

static u64 alloc_ramfs_ino(void)
{
	return __atomic_add_fetch(&next_ramfs_ino, 1, __ATOMIC_RELAXED);
}

static size_t alloc_ramfs_cookie(void)
{
	return __atomic_add_fetch(&next_ramfs_cookie, 1, __ATOMIC_RELAXED);
}

static void ramfs_free_node(struct ramfs_node *node)
{
	if (node->name != node->iname)
		kfree(node->name);
	kfree(node->storage);
	kfree(node);
}

static void ramfs_evict(struct inode *inode)
{
	ramfs_free_node(container_of(inode, struct ramfs_node, inode));
}

static unsigned char mode_to_dt(unsigned int mode)
{
	switch (mode & S_IFMT) {
	case S_IFDIR:
		return DT_DIR;
	case S_IFCHR:
		return DT_CHR;
	case S_IFREG:
		return DT_REG;
	default:
		return DT_UNKNOWN;
	}
}

static struct ramfs_node *find_child(const struct ramfs_node *dir, const char *name, size_t len)
{
	for (struct ramfs_node *n = dir->children; n; n = n->next)
		if (n->namelen == len && !memcmp(n->name, name, len))
			return n;
	return NULL;
}

static bool detach_child(struct ramfs_node *dir, struct ramfs_node *target)
{
	for (struct ramfs_node **pp = &dir->children; *pp; pp = &(*pp)->next) {
		if (*pp == target) {
			*pp = target->next;
			target->next = NULL;
			target->parent = NULL;
			return true;
		}
	}
	return false;
}

static int ramfs_iterate(const struct inode *inode, struct dir_context *ctx)
{
	const struct ramfs_node *dir = container_of(inode, struct ramfs_node, inode);

	if (ctx->pos == 0) {
		if (!ctx->actor(ctx, ".", 1, 1, inode->ino, DT_DIR))
			return 0;
		ctx->pos = 1;
	}
	if (ctx->pos == 1) {
		u64 parent_ino = dir->parent ? dir->parent->inode.ino : inode->ino;

		if (!ctx->actor(ctx, "..", 2, 2, parent_ino, DT_DIR))
			return 0;
		ctx->pos = 2;
	}

	for (const struct ramfs_node *child = dir->children; child; child = child->next) {
		if (child->cookie < ctx->pos)
			continue;
		if (!ctx->actor(ctx, child->name, child->namelen, child->cookie + 1,
				child->inode.ino, mode_to_dt(child->inode.mode)))
			return 0;
		ctx->pos = child->cookie + 1;
	}
	return 0;
}

static int ramfs_lookup(const struct inode *dir, const char *name, size_t len,
			struct inode **out)
{
	const struct ramfs_node *parent = container_of(dir, struct ramfs_node, inode);
	struct ramfs_node *child = find_child(parent, name, len);

	if (!child)
		return -ENOENT;
	*out = &child->inode;
	return 0;
}

static ssize_t ramfs_read(const struct inode *inode, size_t offset, void *buf, size_t count)
{
	const struct ramfs_node *n = container_of(inode, struct ramfs_node, inode);
	const u8 *data = n->storage ? n->storage : n->archive_data;

	memcpy(buf, data + offset, count);
	return count;
}

static int ramfs_truncate(struct inode *inode)
{
	struct ramfs_node *n = container_of(inode, struct ramfs_node, inode);

	kfree(n->storage);
	n->storage = NULL;
	n->archive_data = NULL;
	n->capacity = 0;
	inode->size = 0;
	return 0;
}

static ssize_t ramfs_write(struct inode *inode, size_t offset, const void *buf, size_t count)
{
	struct ramfs_node *n = container_of(inode, struct ramfs_node, inode);
	size_t end;

	if (offset > LONG_MAX || count > LONG_MAX - offset)
		return -EFBIG;
	end = offset + count;
	if (end > n->capacity) {
		size_t required = end > inode->size ? end : inode->size;
		size_t capacity = n->capacity * 2;
		u8 *data;

		/* 优先倍增，内存紧张时只申请本次所需的空间。 */
		if (capacity < required)
			capacity = required;
		data = kmalloc(capacity);
		if (!data && capacity > required) {
			capacity = required;
			data = kmalloc(capacity);
		}
		if (!data)
			return -ENOMEM;
		if (inode->size)
			ramfs_read(inode, 0, data, inode->size);
		kfree(n->storage);
		n->storage = data;
		n->capacity = capacity;
	}
	/* 另一个打开者可能在本句柄的当前位置之前截断过文件。 */
	if (offset > inode->size)
		memset(n->storage + inode->size, 0, offset - inode->size);
	memcpy(n->storage + offset, buf, count);
	if (end > inode->size)
		inode->size = end;
	return count;
}

static int ramfs_create(struct inode *parent, const char *name, size_t len, struct inode **out);
static int ramfs_mkdir(struct inode *parent, const char *name, size_t len,
		       unsigned int mode, struct inode **out);
static int ramfs_unlink(struct inode *parent, const char *name, size_t len, struct inode *target);
static int ramfs_rmdir(struct inode *parent, const char *name, size_t len, struct inode *target);
static int ramfs_rename(struct inode *old_parent, const char *old_name, size_t old_len,
			struct inode *new_parent, const char *new_name, size_t new_len,
			struct inode *source, struct inode *target);

static void setup_dir_ops(struct inode *inode)
{
	inode->lookup = ramfs_lookup;
	inode->iterate = ramfs_iterate;
	inode->create = ramfs_create;
	inode->mkdir = ramfs_mkdir;
	inode->unlink = ramfs_unlink;
	inode->rmdir = ramfs_rmdir;
	inode->rename = ramfs_rename;
	inode->evict = ramfs_evict;
}

static struct ramfs_node *add_child(struct ramfs_node *dir, const char *name, size_t len,
				    unsigned int mode, const struct stream_operations *stream)
{
	struct ramfs_node *node = kzalloc(sizeof(*node));
	struct ramfs_node **tail;

	if (!node)
		return NULL;
	if (len >= RAMFS_INLINE_NAME) {
		node->name = kmalloc(len + 1);
		if (!node->name) {
			kfree(node);
			return NULL;
		}
	} else {
		node->name = node->iname;
	}
	node->parent = dir;
	node->cookie = alloc_ramfs_cookie();
	node->inode.ino = alloc_ramfs_ino();
	node->inode.mode = mode;
	node->inode.evict = ramfs_evict;
	if (S_ISDIR(mode)) {
		node->inode.nlink = 2;
		setup_dir_ops(&node->inode);
		dir->inode.nlink++;
	} else if (stream) {
		node->inode.nlink = 1;
		node->inode.stream = stream;
	} else {
		node->inode.nlink = 1;
		node->inode.read = ramfs_read;
		node->inode.write = ramfs_write;
		node->inode.truncate = ramfs_truncate;
	}
	memcpy(node->name, name, len);
	node->name[len] = '\0';
	node->namelen = len;
	for (tail = &dir->children; *tail; tail = &(*tail)->next)
		;
	*tail = node;
	return node;
}

static int ramfs_create(struct inode *parent, const char *name, size_t len, struct inode **out)
{
	struct ramfs_node *dir = container_of(parent, struct ramfs_node, inode);
	struct ramfs_node *node = add_child(dir, name, len, S_IFREG | 0644, NULL);

	if (!node)
		return -ENOMEM;
	*out = &node->inode;
	return 0;
}

static int ramfs_mkdir(struct inode *parent, const char *name, size_t len,
		       unsigned int mode, struct inode **out)
{
	struct ramfs_node *dir = container_of(parent, struct ramfs_node, inode);
	struct ramfs_node *node = add_child(dir, name, len, S_IFDIR | (mode & 07777U), NULL);

	if (!node)
		return -ENOMEM;
	*out = &node->inode;
	return 0;
}

static int ramfs_unlink(struct inode *parent, const char *name, size_t len,
			struct inode *target_inode)
{
	struct ramfs_node *dir = container_of(parent, struct ramfs_node, inode);
	struct ramfs_node *target = container_of(target_inode, struct ramfs_node, inode);

	(void)name;
	(void)len;
	if (!detach_child(dir, target))
		return -ENOENT;
	target->inode.nlink = 0;
	return 0;
}

static int ramfs_rmdir(struct inode *parent, const char *name, size_t len,
		       struct inode *target_inode)
{
	struct ramfs_node *dir = container_of(parent, struct ramfs_node, inode);
	struct ramfs_node *target = container_of(target_inode, struct ramfs_node, inode);

	(void)name;
	(void)len;
	if (target->children)
		return -ENOTEMPTY;
	if (!detach_child(dir, target))
		return -ENOENT;
	target->inode.nlink = 0;
	dir->inode.nlink--;
	return 0;
}

static int ramfs_rename(struct inode *old_parent, const char *old_name, size_t old_len,
			struct inode *new_parent, const char *new_name, size_t new_len,
			struct inode *source_inode, struct inode *target_inode)
{
	struct ramfs_node *old_dir = container_of(old_parent, struct ramfs_node, inode);
	struct ramfs_node *new_dir = container_of(new_parent, struct ramfs_node, inode);
	struct ramfs_node *source = container_of(source_inode, struct ramfs_node, inode);
	struct ramfs_node *target = target_inode ? container_of(target_inode, struct ramfs_node, inode) : NULL;
	struct ramfs_node **tail;
	char *long_name = NULL;

	(void)old_name;
	(void)old_len;
	if (target && S_ISDIR(target->inode.mode) && target->children)
		return -ENOTEMPTY;
	if (new_len >= RAMFS_INLINE_NAME) {
		long_name = kmalloc(new_len + 1);
		if (!long_name)
			return -ENOMEM;
	}
	if (!detach_child(old_dir, source)) {
		kfree(long_name);
		return -ENOENT;
	}
	if (target) {
		detach_child(new_dir, target);
		if (S_ISDIR(target->inode.mode))
			new_dir->inode.nlink--;
		target->inode.nlink = 0;
	}
	if (source->name != source->iname)
		kfree(source->name);
	if (long_name) {
		memcpy(long_name, new_name, new_len);
		long_name[new_len] = '\0';
		source->name = long_name;
	} else {
		memcpy(source->iname, new_name, new_len);
		source->iname[new_len] = '\0';
		source->name = source->iname;
	}
	source->namelen = new_len;
	source->cookie = alloc_ramfs_cookie();
	source->parent = new_dir;
	for (tail = &new_dir->children; *tail; tail = &(*tail)->next)
		;
	*tail = source;
	if (S_ISDIR(source->inode.mode) && old_dir != new_dir) {
		old_dir->inode.nlink--;
		new_dir->inode.nlink++;
	}
	return 0;
}

int ramfs_add_device(struct inode *parent, const char *name, const struct stream_operations *ops)
{
	struct ramfs_node *dir = container_of(parent, struct ramfs_node, inode);
	size_t len = strlen(name);

	if (parent->lookup != ramfs_lookup)
		return -ENOTDIR;
	if (find_child(dir, name, len))
		return -EEXIST;
	return add_child(dir, name, len, S_IFCHR | 0666, ops) ? 0 : -ENOMEM;
}

int ramfs_add(struct ramfs_node *root, const char *path, unsigned int mode,
	      const u8 *data, size_t size)
{
	struct ramfs_node *dir = root, *node;
	const char *name;
	size_t len;

	/* cpio 常用 ./ 前缀。只接收相对成员名，目录须出现在子项之前。 */
	while (path[0] == '.' && path[1] == '/')
		path += 2;
	if (S_ISDIR(mode) && !strcmp(path, ".")) {
		root->inode.mode = mode;
		return 0;
	}
	for (;;) {
		name = path;
		while (*path && *path != '/')
			path++;
		len = path - name;
		if (!len || (len == 1 && *name == '.') ||
		    (len == 2 && !memcmp(name, "..", 2)))
			return -EINVAL;
		node = find_child(dir, name, len);
		if (!*path)
			break;
		if (!node)
			return -ENOENT;
		if (!node->inode.lookup)
			return -ENOTDIR;
		dir = node;
		path++;
	}
	if (node)
		return -EEXIST;
	node = add_child(dir, name, len, mode, NULL);
	if (!node)
		return -ENOMEM;
	node->archive_data = data;
	node->inode.size = size;
	return 0;
}

void ramfs_destroy(struct inode *root)
{
	struct ramfs_node *node = container_of(root, struct ramfs_node, inode);

	/* 逐层摘下子节点，回到父节点时继续释放下一个兄弟。 */
	for (;;) {
		struct ramfs_node *child = node->children;
		struct ramfs_node *parent = node->parent;

		if (child) {
			node->children = child->next;
			node = child;
		} else {
			ramfs_free_node(node);
			if (!parent)
				return;
			node = parent;
		}
	}
}

int ramfs_mount(const void *archive, size_t size, struct inode **out)
{
	struct ramfs_node *root = kzalloc(sizeof(*root));
	int err;

	if (!root)
		return -ENOMEM;
	root->name = root->iname;
	root->inode.ino = alloc_ramfs_ino();
	root->inode.mode = S_IFDIR | 0755;
	root->inode.nlink = 2;
	setup_dir_ops(&root->inode);
	err = initramfs_unpack(root, archive, size);
	if (err) {
		ramfs_destroy(&root->inode);
		return err;
	}
	*out = &root->inode;
	return 0;
}
