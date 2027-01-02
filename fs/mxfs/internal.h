#ifndef _FS_MXFS_INTERNAL_H
#define _FS_MXFS_INTERNAL_H

#include <minux/byteorder.h>
#include <minux/mutex.h>
#include <minux/mxfs.h>
#include <minux/string.h>

enum mxfs_resource { MXFS_RES_BLOCK, MXFS_RES_INODE, MXFS_NR_BITMAPS };

/* 两张位图内部统一使用从 0 开始的位号，可分配区间为 [first, end)。 */
struct mxfs_bitmap {
	u8 **pages;
	u64 start;	/* 位图在设备上的起始块号 */
	u64 first, end;
	u64 next, free;
};

/*
 * 实例级单把可睡眠 Mutex 统一串行化位图分配、inode 整块 RMW、共用 scratch 与错误状态。
 * 公开接口负责加解锁；已持锁路径调用 *_locked 内部接口，避免递归加锁与跨层竞争。
 */
struct mxfs {
	struct block_device *dev;
	struct mxfs_layout layout;
	struct mutex lock;
	struct list_head nodes;	/* 运行时对象，最终回收或卸载时摘除。 */
	struct mxfs_bitmap maps[MXFS_NR_BITMAPS];
	u8 *scratch;
	bool failed;
};

static inline u16 mxfs_get_le16(const u8 *p)
{
	u16 value;

	memcpy(&value, p, sizeof(value));
	return le16_to_cpu(value);
}

static inline u32 mxfs_get_le32(const u8 *p)
{
	u32 value;

	memcpy(&value, p, sizeof(value));
	return le32_to_cpu(value);
}

static inline u64 mxfs_get_le64(const u8 *p)
{
	u64 value;

	memcpy(&value, p, sizeof(value));
	return le64_to_cpu(value);
}

static inline void mxfs_put_le16(u8 *p, u16 value)
{
	u16 raw = cpu_to_le16(value);

	memcpy(p, &raw, sizeof(raw));
}

static inline void mxfs_put_le32(u8 *p, u32 value)
{
	u32 raw = cpu_to_le32(value);

	memcpy(p, &raw, sizeof(raw));
}

static inline void mxfs_put_le64(u8 *p, u64 value)
{
	u64 raw = cpu_to_le64(value);

	memcpy(p, &raw, sizeof(raw));
}

static inline bool mxfs_zero_bytes(const u8 *buf, size_t len)
{
	for (size_t i = 0; i < len; i++)
		if (buf[i])
			return false;
	return true;
}

/* 单次文件操作持有表块副本和已校验的叶子，均不跨请求保留。 */
struct mxfs_slot {
	u8 *buf;
	u64 block;
	unsigned int offset;
};

struct mxfs_tree {
	struct mxfs_disk_inode inode;
	struct mxfs_extent_node *leaves[MXFS_EXTENT_ROOT_MAX];
};

struct mxfs_request {
	struct mxfs *fs;
	struct mxfs_slot slot;
	struct mxfs_tree tree;
};

int mxfs_inode_create_locked(struct mxfs *fs, u32 mode, u64 *ino,
			     struct mxfs_disk_inode *out, struct mxfs_slot *slot);
int mxfs_clear_inode_locked(struct mxfs *fs, u64 ino, struct mxfs_slot *slot);
ssize_t mxfs_file_io_locked(struct mxfs *fs, u64 ino, u64 offset, void *dst, const void *src,
			    size_t count);
int mxfs_write_chunk_locked(struct mxfs_request *req, u64 block, u64 offset,
			    const u8 *src, size_t n, bool commit);
struct dir_context;
struct mxfs_entry {
	u64 ino;
	struct mxfs_disk_inode inode;
	u64 dir_size;
	bool created;
};

/* mode 为 0 时仅查找，普通文件可命中已有项，目录必须新建。 */
int mxfs_dir_open_locked(struct mxfs *fs, u64 dir, const char *name, size_t len,
			 u32 mode, struct mxfs_entry *out);
int mxfs_dir_remove_locked(struct mxfs *fs, u64 dir, const char *name, size_t len,
			   u64 ino, bool is_dir);
int mxfs_truncate_locked(struct mxfs *fs, u64 ino, bool evict);
int mxfs_dir_iterate_locked(struct mxfs *fs, u64 dir, u64 parent, struct dir_context *ctx);
int mxfs_dir_root(struct mxfs *fs, struct mxfs_disk_inode *root);

int mxfs_flush_locked(struct mxfs *fs);
int mxfs_sync_locked(struct mxfs *fs);
int mxfs_write_locked(struct mxfs *fs, u64 block, const void *buf, bool sync);
int mxfs_load_inode_locked(struct mxfs *fs, u64 ino, struct mxfs_slot *slot,
			   struct mxfs_disk_inode *inode);
int mxfs_store_inode_locked(struct mxfs *fs, const struct mxfs_slot *slot,
			    const struct mxfs_disk_inode *inode);

int mxfs_tree_load_locked(struct mxfs *fs, struct mxfs_tree *tree);
void mxfs_tree_release(struct mxfs_tree *tree);
u64 mxfs_tree_lookup(const struct mxfs_tree *tree, u32 logical);
int mxfs_tree_insert_locked(struct mxfs *fs, struct mxfs_tree *tree, u32 logical,
			    u64 physical, unsigned int *dirty);
int mxfs_tree_sync_locked(struct mxfs *fs, const struct mxfs_tree *tree, unsigned int dirty);

bool mxfs_blocks_allocated_locked(const struct mxfs *fs, u64 start, u32 length);
int mxfs_alloc_block_locked(struct mxfs *fs, u64 *block_no);
int mxfs_free_block_locked(struct mxfs *fs, u64 block_no);
int mxfs_alloc_inode_locked(struct mxfs *fs, u64 *ino);
int mxfs_free_inode_locked(struct mxfs *fs, u64 ino);
int mxfs_inode_allocated_locked(const struct mxfs *fs, u64 ino);
int mxfs_validate_root_inode(struct block_device *dev, const struct mxfs_layout *layout,
			     u8 *block_buf, bool log_err);

#endif
