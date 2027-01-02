#include <minux/errno.h>
#include <minux/printk.h>
#include <minux/stat.h>
#include "internal.h"

_Static_assert(MXFS_MODE_TYPE == S_IFMT &&
	       MXFS_MODE_DIR == S_IFDIR &&
	       MXFS_MODE_REG == S_IFREG &&
	       MXFS_MODE_PERM == (S_ISUID | S_ISGID | S_ISVTX | S_IRWXU | S_IRWXG | S_IRWXO),
	       "MXFS mode masks must match Minux stat.h definitions");

static bool valid_mode(u32 mode)
{
	u32 type = mode & MXFS_MODE_TYPE;

	return !(mode & ~MXFS_MODE_ALL) &&
	       (type == MXFS_MODE_REG || type == MXFS_MODE_DIR);
}

static void encode_timestamp(u8 *dst, const struct mxfs_timestamp *ts)
{
	mxfs_put_le64(dst + MXFS_TS_SEC, (u64)ts->sec);
	mxfs_put_le32(dst + MXFS_TS_NSEC, ts->nsec);
	mxfs_put_le32(dst + MXFS_TS_RESERVED, ts->reserved);
}

static void decode_timestamp(const u8 *src, struct mxfs_timestamp *ts)
{
	ts->sec = (s64)mxfs_get_le64(src + MXFS_TS_SEC);
	ts->nsec = mxfs_get_le32(src + MXFS_TS_NSEC);
	ts->reserved = mxfs_get_le32(src + MXFS_TS_RESERVED);
}

static bool valid_timestamp(const struct mxfs_timestamp *ts)
{
	return ts->nsec < MXFS_NSEC_MAX && !ts->reserved;
}

int mxfs_inode_init(struct mxfs_disk_inode *inode, u32 mode)
{
	if (!inode || !valid_mode(mode))
		return -EINVAL;
	memset(inode, 0, sizeof(*inode));
	inode->mode = mode;
	inode->nlink = (mode & MXFS_MODE_TYPE) == MXFS_MODE_DIR ? MXFS_ROOT_NLINK : 1U;
	mxfs_extent_root_init(&inode->extent_root);
	return 0;
}

void mxfs_inode_encode(u8 *dst, const struct mxfs_disk_inode *inode)
{
	memset(dst, 0, MXFS_INODE_SIZE);
	mxfs_put_le32(dst + MXFS_INO_MODE, inode->mode);
	mxfs_put_le32(dst + MXFS_INO_NLINK, inode->nlink);
	mxfs_put_le32(dst + MXFS_INO_UID, inode->uid);
	mxfs_put_le32(dst + MXFS_INO_GID, inode->gid);
	mxfs_put_le64(dst + MXFS_INO_SIZE, inode->size);
	mxfs_put_le64(dst + MXFS_INO_BLOCKS, inode->blocks);
	encode_timestamp(dst + MXFS_INO_ATIME, &inode->atime);
	encode_timestamp(dst + MXFS_INO_MTIME, &inode->mtime);
	encode_timestamp(dst + MXFS_INO_CTIME, &inode->ctime);
	encode_timestamp(dst + MXFS_INO_BTIME, &inode->btime);
	mxfs_put_le32(dst + MXFS_INO_FLAGS, inode->flags);
	mxfs_put_le32(dst + MXFS_INO_GENERATION, inode->generation);
	memcpy(dst + MXFS_INO_RESERVED, inode->reserved, MXFS_INO_RESERVED_LEN);
	mxfs_extent_root_encode(dst + MXFS_INO_EXTENT_ROOT, &inode->extent_root);
}

void mxfs_inode_decode(const u8 *src, struct mxfs_disk_inode *inode)
{
	memset(inode, 0, sizeof(*inode));
	inode->mode = mxfs_get_le32(src + MXFS_INO_MODE);
	inode->nlink = mxfs_get_le32(src + MXFS_INO_NLINK);
	inode->uid = mxfs_get_le32(src + MXFS_INO_UID);
	inode->gid = mxfs_get_le32(src + MXFS_INO_GID);
	inode->size = mxfs_get_le64(src + MXFS_INO_SIZE);
	inode->blocks = mxfs_get_le64(src + MXFS_INO_BLOCKS);
	decode_timestamp(src + MXFS_INO_ATIME, &inode->atime);
	decode_timestamp(src + MXFS_INO_MTIME, &inode->mtime);
	decode_timestamp(src + MXFS_INO_CTIME, &inode->ctime);
	decode_timestamp(src + MXFS_INO_BTIME, &inode->btime);
	inode->flags = mxfs_get_le32(src + MXFS_INO_FLAGS);
	inode->generation = mxfs_get_le32(src + MXFS_INO_GENERATION);
	memcpy(inode->reserved, src + MXFS_INO_RESERVED, MXFS_INO_RESERVED_LEN);
	mxfs_extent_root_decode(src + MXFS_INO_EXTENT_ROOT, &inode->extent_root);
}

int mxfs_inode_validate(const struct mxfs_disk_inode *inode, const struct mxfs_layout *layout)
{
	u64 data_blocks;
	int err;

	if (!inode || !layout || layout->data_start >= layout->block_count)
		return -EINVAL;
	if (!valid_mode(inode->mode))
		return -EINVAL;
	if (!valid_timestamp(&inode->atime) || !valid_timestamp(&inode->mtime) ||
	    !valid_timestamp(&inode->ctime) || !valid_timestamp(&inode->btime))
		return -EINVAL;
	err = mxfs_extent_root_validate(&inode->extent_root, layout);
	if (err)
		return err;

	data_blocks = layout->block_count - layout->data_start;
	if (inode->blocks > data_blocks)
		return -EINVAL;
	if (inode->extent_root.header.depth == 0) {
		u64 mapped = 0;

		for (u16 i = 0; i < inode->extent_root.header.entries; i++)
			mapped += inode->extent_root.extents[i].length;
		if (inode->blocks != mapped)
			return -EINVAL;
	} else if (inode->blocks < inode->extent_root.header.entries) {
		return -EINVAL;
	}
	return 0;
}

int mxfs_validate_root_inode(struct block_device *dev, const struct mxfs_layout *layout,
			     u8 *block_buf, bool log_err)
{
	struct mxfs_disk_inode root;
	int err = mxfs_read_block(dev, layout->inode_table_start, block_buf);

	if (err) {
		if (log_err)
			pr_warn("mxfs: root inode read failed (%d)\n", err);
		return err;
	}
	if (mxfs_zero_bytes(block_buf, MXFS_INODE_SIZE)) {
		if (log_err)
			pr_warn("mxfs: uninitialized root inode\n");
		return -EINVAL;
	}
	mxfs_inode_decode(block_buf, &root);
	if (mxfs_inode_validate(&root, layout) ||
	    (root.mode & MXFS_MODE_TYPE) != MXFS_MODE_DIR ||
	    root.nlink < MXFS_ROOT_NLINK) {
		if (log_err)
			pr_warn("mxfs: corrupt root inode\n");
		return -EINVAL;
	}
	return 0;
}

int mxfs_inode_create_locked(struct mxfs *fs, u32 mode, u64 *ino,
			     struct mxfs_disk_inode *out, struct mxfs_slot *slot)
{
	struct mxfs_disk_inode init;
	u64 allocated;
	int err = mxfs_inode_init(&init, mode);

	if (err)
		return err;
	err = mxfs_alloc_inode_locked(fs, &allocated);
	if (err)
		return err;
	if (!mxfs_inode_loc(&fs->layout, allocated, &slot->block, &slot->offset)) {
		fs->failed = true;
		return -EIO;
	}
	err = mxfs_read_block(fs->dev, slot->block, slot->buf);
	if (err) {
		/* 尚未写表块，只有 inode 位图需要回滚。 */
		int rollback = mxfs_free_inode_locked(fs, allocated);

		return rollback ? rollback : err;
	}
	err = mxfs_store_inode_locked(fs, slot, &init);
	if (!err) {
		*ino = allocated;
		if (out)
			*out = init;
	}
	return err;
}

int mxfs_inode_create(struct mxfs *fs, u32 mode, u64 *ino, struct mxfs_disk_inode *out)
{
	struct mxfs_slot slot;
	int err;

	if (!ino)
		return -EINVAL;
	*ino = 0;
	if (!fs)
		return -EINVAL;
	mutex_lock(&fs->lock);
	slot.buf = fs->scratch;
	err = mxfs_inode_create_locked(fs, mode, ino, out, &slot);
	mutex_unlock(&fs->lock);
	return err;
}

/* 持锁期间保留整个表块，提交时无需再读盘，也不会覆盖相邻的 15 个槽位。 */
int mxfs_load_inode_locked(struct mxfs *fs, u64 ino, struct mxfs_slot *slot,
			   struct mxfs_disk_inode *inode)
{
	struct mxfs_disk_inode decoded;
	int err;

	if (!mxfs_inode_loc(&fs->layout, ino, &slot->block, &slot->offset))
		return -EINVAL;
	err = mxfs_inode_allocated_locked(fs, ino);
	if (err)
		return err;
	err = mxfs_read_block(fs->dev, slot->block, slot->buf);
	if (err)
		return err;
	mxfs_inode_decode(slot->buf + slot->offset, &decoded);
	err = mxfs_inode_validate(&decoded, &fs->layout);
	if (err)
		return err;
	if (ino == MXFS_ROOT_INO && ((decoded.mode & MXFS_MODE_TYPE) != MXFS_MODE_DIR ||
				     decoded.nlink < MXFS_ROOT_NLINK))
		return -EINVAL;
	*inode = decoded;
	return 0;
}

int mxfs_store_inode_locked(struct mxfs *fs, const struct mxfs_slot *slot,
			    const struct mxfs_disk_inode *inode)
{
	mxfs_inode_encode(slot->buf + slot->offset, inode);
	return mxfs_write_locked(fs, slot->block, slot->buf, true);
}

int mxfs_inode_read(struct mxfs *fs, u64 ino, struct mxfs_disk_inode *out)
{
	struct mxfs_slot slot;
	int err;

	if (!fs || !out)
		return -EINVAL;
	mutex_lock(&fs->lock);
	slot.buf = fs->scratch;
	err = mxfs_load_inode_locked(fs, ino, &slot, out);
	mutex_unlock(&fs->lock);
	return err;
}

int mxfs_inode_write(struct mxfs *fs, u64 ino, const struct mxfs_disk_inode *inode)
{
	struct mxfs_disk_inode current;
	struct mxfs_slot slot;
	int err;

	if (!fs || !inode || mxfs_inode_validate(inode, &fs->layout))
		return -EINVAL;
	if (ino == MXFS_ROOT_INO && inode->nlink < MXFS_ROOT_NLINK)
		return -EINVAL;

	mutex_lock(&fs->lock);
	slot.buf = fs->scratch;
	err = mxfs_load_inode_locked(fs, ino, &slot, &current);
	if (!err && (current.mode & MXFS_MODE_TYPE) != (inode->mode & MXFS_MODE_TYPE))
		err = -EINVAL;
	if (!err)
		err = mxfs_store_inode_locked(fs, &slot, inode);
	mutex_unlock(&fs->lock);
	return err;
}

/* 仅限确定无引用、无数据的 inode。调用者持锁并提供该表块的最新副本。 */
int mxfs_clear_inode_locked(struct mxfs *fs, u64 ino, struct mxfs_slot *slot)
{
	memset(slot->buf + slot->offset, 0, MXFS_INODE_SIZE);
	int err = mxfs_write_locked(fs, slot->block, slot->buf, true);

	return err ? err : mxfs_free_inode_locked(fs, ino);
}

int mxfs_inode_delete(struct mxfs *fs, u64 ino)
{
	struct mxfs_disk_inode current;
	struct mxfs_slot slot;
	int err;

	if (!fs || ino <= MXFS_ROOT_INO)
		return -EINVAL;

	mutex_lock(&fs->lock);
	slot.buf = fs->scratch;
	err = mxfs_load_inode_locked(fs, ino, &slot, &current);
	if (err == -ENOENT)
		err = -EINVAL;
	if (!err && (current.blocks || current.extent_root.header.depth ||
		     current.extent_root.header.entries))
		err = -EBUSY;
	if (!err)
		err = mxfs_clear_inode_locked(fs, ino, &slot);
	mutex_unlock(&fs->lock);
	return err;
}
