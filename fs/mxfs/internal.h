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
 * 加锁顺序：inode_lock -> lock（空间分配器锁）。
 * space.c 只获取 lock；inode.c 先持 inode_lock 保护整块 RMW 与 inode_scratch，
 * 需要查询或修改位图与错误状态时再获取 lock，禁止反向加锁或递归获取。
 */
struct mxfs {
	struct block_device *dev;
	struct mxfs_layout layout;
	struct mutex inode_lock;
	struct mutex lock;
	struct mxfs_bitmap maps[MXFS_NR_BITMAPS];
	u8 *scratch;
	u8 *inode_scratch;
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

bool mxfs_is_failed(struct mxfs *fs);
void mxfs_mark_failed(struct mxfs *fs);
int mxfs_inode_allocated(struct mxfs *fs, u64 ino);
int mxfs_validate_root_inode(struct block_device *dev, const struct mxfs_layout *layout,
			     u8 *block_buf, bool log_err);

#endif
