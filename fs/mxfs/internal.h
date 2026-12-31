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

int mxfs_alloc_block_locked(struct mxfs *fs, u64 *block_no);
int mxfs_free_block_locked(struct mxfs *fs, u64 block_no);
int mxfs_alloc_inode_locked(struct mxfs *fs, u64 *ino);
int mxfs_free_inode_locked(struct mxfs *fs, u64 ino);
int mxfs_inode_allocated_locked(const struct mxfs *fs, u64 ino);
int mxfs_validate_root_inode(struct block_device *dev, const struct mxfs_layout *layout,
			     u8 *block_buf, bool log_err);

#endif
