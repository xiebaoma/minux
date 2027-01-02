#include <minux/container_of.h>
#include <minux/errno.h>
#include <minux/hash.h>
#include <minux/limits.h>
#include <minux/list.h>
#include <minux/ramfs.h>
#include <minux/slab.h>
#include <minux/spinlock.h>
#include <minux/string.h>
#include "internal.h"

#define RAMFS_INLINE_NAME 32
#define RAMFS_INITIAL_BUCKETS 256

union ramfs_name {
	char iname[RAMFS_INLINE_NAME];
	char *long_name;
};

struct ramfs_node {
	struct inode inode;
	struct ramfs_node *parent;
	struct list_head sibling;
	struct hash_node hash_node;
	size_t cookie;			/* 按插入顺序递增，保证边删边枚举不漏项。 */
	u32 namelen;
	u32 hash;
	union {
		struct list_head children;
		struct {
			union {
				const u8 *archive_data;
				u8 *storage;
			};
			size_t capacity;	/* 非零时持有可写 storage，否则借用归档数据。 */
		};
	};
	union ramfs_name name;
};

_Static_assert(sizeof(struct ramfs_node) == 256, "ramfs_node must be 256 bytes");

/* 各挂载实例共享名字索引。解包和销毁私有树也会访问它，不能只依赖 VFS 的锁。 */
static struct spinlock hash_lock = SPINLOCK_INIT;
static struct hash_node *initial_buckets[RAMFS_INITIAL_BUCKETS];
static struct hash_node **dynamic_buckets;
static size_t bucket_count = RAMFS_INITIAL_BUCKETS;
static size_t entry_count;
static u64 next_ramfs_ino;
static size_t next_ramfs_cookie = 1;

static u64 alloc_ramfs_ino(void)
{
	return __atomic_add_fetch(&next_ramfs_ino, 1, __ATOMIC_RELAXED);
}

static const char *node_name(const struct ramfs_node *node)
{
	return node->namelen < RAMFS_INLINE_NAME ? node->name.iname : node->name.long_name;
}

static int init_name(union ramfs_name *dest, const char *name, size_t len)
{
	char *buf = dest->iname;

	if (len > UINT_MAX)
		return -ENAMETOOLONG;
	if (len >= RAMFS_INLINE_NAME) {
		buf = kmalloc(len + 1);
		if (!buf)
			return -ENOMEM;
		dest->long_name = buf;
	}
	memcpy(buf, name, len);
	buf[len] = '\0';
	return 0;
}

static void free_name(struct ramfs_node *node)
{
	if (node->namelen >= RAMFS_INLINE_NAME)
		kfree(node->name.long_name);
}

static void free_storage(struct ramfs_node *node)
{
	if (node->capacity)
		kfree(node->storage);
}

static void ramfs_free_node(struct ramfs_node *node)
{
	free_name(node);
	if (S_ISREG(node->inode.mode))
		free_storage(node);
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

static struct hash_node **ramfs_buckets(void)
{
	return dynamic_buckets ? dynamic_buckets : initial_buckets;
}

static struct hash_node **ramfs_bucket(u32 hash)
{
	return &ramfs_buckets()[hash & (bucket_count - 1)];
}

/* 持有 hash_lock。扩容失败时沿用旧桶，插入仍可完成。 */
static void resize_hash(size_t count)
{
	struct hash_node **buckets = ramfs_buckets();
	struct hash_node **new_buckets = initial_buckets;

	if (count > RAMFS_INITIAL_BUCKETS) {
		if (count > SIZE_MAX / sizeof(*new_buckets))
			return;
		new_buckets = kzalloc(count * sizeof(*new_buckets));
		if (!new_buckets)
			return;
	}
	for (size_t i = 0; i < bucket_count; i++) {
		while (buckets[i]) {
			struct hash_node *link = buckets[i];
			struct ramfs_node *node = container_of(link, struct ramfs_node, hash_node);

			hash_del(link);
			hash_add(&new_buckets[node->hash & (count - 1)], link);
		}
	}
	kfree(dynamic_buckets);
	dynamic_buckets = new_buckets == initial_buckets ? NULL : new_buckets;
	bucket_count = count;
}

static struct ramfs_node *find_child(const struct ramfs_node *dir, const char *name, size_t len)
{
	u32 hash = hash_bytes(name, len, (uintptr_t)dir);
	struct ramfs_node *found = NULL;
	unsigned long irq = spin_lock_irqsave(&hash_lock);

	for (struct hash_node *link = *ramfs_bucket(hash); link; link = link->next) {
		struct ramfs_node *node = container_of(link, struct ramfs_node, hash_node);

		if (node->hash == hash && node->parent == dir && node->namelen == len &&
		    !memcmp(node_name(node), name, len)) {
			found = node;
			break;
		}
	}
	spin_unlock_irqrestore(&hash_lock, irq);
	return found;
}

static void attach_child(struct ramfs_node *dir, struct ramfs_node *node)
{
	unsigned long irq;

	node->parent = dir;
	node->hash = hash_bytes(node_name(node), node->namelen, (uintptr_t)dir);
	irq = spin_lock_irqsave(&hash_lock);
	if (entry_count >= 2 * bucket_count)
		resize_hash(2 * bucket_count);
	hash_add(ramfs_bucket(node->hash), &node->hash_node);
	entry_count++;
	node->cookie = ++next_ramfs_cookie;
	list_add_tail(&node->sibling, &dir->children);
	if (S_ISDIR(node->inode.mode))
		dir->inode.nlink++;
	spin_unlock_irqrestore(&hash_lock, irq);
}

static void detach_child(struct ramfs_node *node)
{
	unsigned long irq = spin_lock_irqsave(&hash_lock);

	hash_del(&node->hash_node);
	if (--entry_count == RAMFS_INITIAL_BUCKETS && dynamic_buckets)
		resize_hash(RAMFS_INITIAL_BUCKETS);
	list_del(&node->sibling);
	if (S_ISDIR(node->inode.mode))
		node->parent->inode.nlink--;
	node->parent = NULL;
	spin_unlock_irqrestore(&hash_lock, irq);
}

static int ramfs_iterate(const struct inode *inode, struct dir_context *ctx)
{
	const struct ramfs_node *dir = container_of(inode, struct ramfs_node, inode);
	const struct ramfs_node *child;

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

	list_for_each_entry(child, &dir->children, sibling) {
		if (child->cookie < ctx->pos)
			continue;
		if (!ctx->actor(ctx, node_name(child), child->namelen, child->cookie + 1,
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
	const u8 *data = n->capacity ? n->storage : n->archive_data;

	memcpy(buf, data + offset, count);
	return count;
}

static int ramfs_truncate(struct inode *inode)
{
	struct ramfs_node *n = container_of(inode, struct ramfs_node, inode);

	free_storage(n);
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
		free_storage(n);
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

static int ramfs_create(struct inode *parent, const char *name, size_t len,
			struct inode **out, bool *created);
static int ramfs_mkdir(struct inode *parent, const char *name, size_t len,
		       unsigned int mode, struct inode **out);
static int ramfs_unlink(struct inode *parent, const char *name, size_t len, struct inode *target);
static int ramfs_rmdir(struct inode *parent, const char *name, size_t len, struct inode *target);
static int ramfs_rename(struct inode *old_parent, const char *old_name, size_t old_len,
			struct inode *new_parent, const char *new_name, size_t new_len,
			struct inode *source, struct inode *target);

static void init_dir(struct ramfs_node *dir)
{
	struct inode *inode = &dir->inode;

	INIT_LIST_HEAD(&dir->children);
	inode->nlink = 2;
	inode->lookup = ramfs_lookup;
	inode->iterate = ramfs_iterate;
	inode->create = ramfs_create;
	inode->mkdir = ramfs_mkdir;
	inode->unlink = ramfs_unlink;
	inode->rmdir = ramfs_rmdir;
	inode->rename = ramfs_rename;
	inode->evict = ramfs_evict;
}

static int add_child(struct ramfs_node *dir, const char *name, size_t len,
		     unsigned int mode, struct inode **out)
{
	struct ramfs_node *node = kzalloc(sizeof(*node));
	int err;

	if (!node)
		return -ENOMEM;
	err = init_name(&node->name, name, len);
	if (err) {
		kfree(node);
		return err;
	}
	node->namelen = len;
	node->inode.ino = alloc_ramfs_ino();
	node->inode.mode = mode;
	if (S_ISDIR(mode)) {
		init_dir(node);
	} else {
		node->inode.nlink = 1;
		node->inode.evict = ramfs_evict;
	}
	if (S_ISREG(mode)) {
		node->inode.read = ramfs_read;
		node->inode.write = ramfs_write;
		node->inode.truncate = ramfs_truncate;
	}
	attach_child(dir, node);
	*out = &node->inode;
	return 0;
}

static int ramfs_create(struct inode *parent, const char *name, size_t len,
			struct inode **out, bool *created)
{
	struct ramfs_node *dir = container_of(parent, struct ramfs_node, inode);

	*created = true;
	return add_child(dir, name, len, S_IFREG | 0644, out);
}

static int ramfs_mkdir(struct inode *parent, const char *name, size_t len,
		       unsigned int mode, struct inode **out)
{
	struct ramfs_node *dir = container_of(parent, struct ramfs_node, inode);

	return add_child(dir, name, len, S_IFDIR | (mode & 07777U), out);
}

static int ramfs_unlink(struct inode *parent, const char *name, size_t len,
			struct inode *target_inode)
{
	struct ramfs_node *dir = container_of(parent, struct ramfs_node, inode);
	struct ramfs_node *target = container_of(target_inode, struct ramfs_node, inode);

	(void)name;
	(void)len;
	if (target->parent != dir)
		return -ENOENT;
	detach_child(target);
	target->inode.nlink = 0;
	return 0;
}

static int ramfs_rmdir(struct inode *parent, const char *name, size_t len,
		       struct inode *target_inode)
{
	struct ramfs_node *target = container_of(target_inode, struct ramfs_node, inode);

	if (!list_empty(&target->children))
		return -ENOTEMPTY;
	return ramfs_unlink(parent, name, len, target_inode);
}

static int ramfs_rename(struct inode *old_parent, const char *old_name, size_t old_len,
			struct inode *new_parent, const char *new_name, size_t new_len,
			struct inode *source_inode, struct inode *target_inode)
{
	struct ramfs_node *old_dir = container_of(old_parent, struct ramfs_node, inode);
	struct ramfs_node *new_dir = container_of(new_parent, struct ramfs_node, inode);
	struct ramfs_node *source = container_of(source_inode, struct ramfs_node, inode);
	struct ramfs_node *target = target_inode ? container_of(target_inode, struct ramfs_node, inode) : NULL;
	union ramfs_name name = { 0 };
	int err;

	(void)old_name;
	(void)old_len;
	if (source->parent != old_dir || (target && target->parent != new_dir))
		return -ENOENT;
	if (source == target)
		return 0;
	if (target && S_ISDIR(target->inode.mode) && !list_empty(&target->children))
		return -ENOTEMPTY;
	err = init_name(&name, new_name, new_len);
	if (err)
		return err;

	detach_child(source);
	if (target) {
		detach_child(target);
		target->inode.nlink = 0;
	}
	free_name(source);
	source->name = name;
	source->namelen = new_len;
	attach_child(new_dir, source);
	return 0;
}

int ramfs_add_device(struct inode *parent, const char *name, const struct stream_operations *ops)
{
	struct ramfs_node *dir = container_of(parent, struct ramfs_node, inode);
	struct inode *inode;
	size_t len = strlen(name);
	int err;

	if (parent->lookup != ramfs_lookup)
		return -ENOTDIR;
	if (find_child(dir, name, len))
		return -EEXIST;
	err = add_child(dir, name, len, S_IFCHR | 0666, &inode);
	if (!err)
		inode->stream = ops;
	return err;
}

int ramfs_add(struct ramfs_node *root, const char *path, unsigned int mode,
	      const u8 *data, size_t size)
{
	struct ramfs_node *dir = root, *node;
	struct inode *inode;
	const char *name;
	size_t len;
	int err;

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
	err = add_child(dir, name, len, mode, &inode);
	if (err)
		return err;
	if (S_ISREG(mode))
		container_of(inode, struct ramfs_node, inode)->archive_data = data;
	inode->size = size;
	return 0;
}

void ramfs_destroy(struct inode *root)
{
	struct ramfs_node *node = container_of(root, struct ramfs_node, inode);

	/* 自底向上释放，挂载根不在名字索引中。 */
	while (node) {
		if (S_ISDIR(node->inode.mode) && !list_empty(&node->children)) {
			node = list_first_entry(&node->children, struct ramfs_node, sibling);
			continue;
		}
		struct ramfs_node *parent = node->parent;

		if (parent)
			detach_child(node);
		ramfs_free_node(node);
		node = parent;
	}
}

int ramfs_mount(const void *archive, size_t size, struct inode **out)
{
	struct ramfs_node *root = kzalloc(sizeof(*root));
	int err;

	if (!root)
		return -ENOMEM;
	root->inode.ino = alloc_ramfs_ino();
	root->inode.mode = S_IFDIR | 0755;
	init_dir(root);
	err = initramfs_unpack(root, archive, size);
	if (err) {
		ramfs_destroy(&root->inode);
		return err;
	}
	*out = &root->inode;
	return 0;
}
