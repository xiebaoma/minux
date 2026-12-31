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

int mxfs_inode_init(struct mxfs_inode *inode, u32 mode)
{
	if (!inode || !valid_mode(mode))
		return -EINVAL;
	memset(inode, 0, sizeof(*inode));
	inode->mode = mode;
	inode->nlink = (mode & MXFS_MODE_TYPE) == MXFS_MODE_DIR ? MXFS_ROOT_NLINK : 1U;
	mxfs_extent_root_init(&inode->extent_root);
	return 0;
}

void mxfs_inode_encode(u8 *dst, const struct mxfs_inode *inode)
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

void mxfs_inode_decode(const u8 *src, struct mxfs_inode *inode)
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

int mxfs_inode_validate(const struct mxfs_inode *inode, const struct mxfs_layout *layout)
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
	struct mxfs_inode root;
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

static int sync_inode_block(struct mxfs *fs, u64 block_no)
{
	int err = mxfs_write_block(fs->dev, block_no, fs->inode_scratch);

	if (!err)
		err = mxfs_flush(fs->dev);
	if (err)
		mxfs_mark_failed(fs);
	return err;
}

int mxfs_inode_create(struct mxfs *fs, u32 mode, u64 *ino, struct mxfs_inode *out)
{
	struct mxfs_inode init;
	unsigned int offset;
	u64 allocated = 0, block_no;
	int err;

	if (!ino)
		return -EINVAL;
	*ino = 0;
	if (!fs)
		return -EINVAL;
	err = mxfs_inode_init(&init, mode);
	if (err)
		return err;

	mutex_lock(&fs->inode_lock);
	if (mxfs_is_failed(fs)) {
		err = -EIO;
		goto out;
	}
	err = mxfs_alloc_inode(fs, &allocated);
	if (err)
		goto out;
	if (!mxfs_inode_loc(&fs->layout, allocated, &block_no, &offset)) {
		mxfs_mark_failed(fs);
		err = -EIO;
		goto out;
	}
	err = mxfs_read_block(fs->dev, block_no, fs->inode_scratch);
	if (err) {
		/* 尚未向该 inode 块写入任何字节，磁盘状态确定，可以回滚刚分配的位图位。 */
		(void)mxfs_free_inode(fs, allocated);
		goto out;
	}
	mxfs_inode_encode(fs->inode_scratch + offset, &init);
	err = sync_inode_block(fs, block_no);
	if (!err) {
		*ino = allocated;
		if (out)
			*out = init;
	}
out:
	mutex_unlock(&fs->inode_lock);
	return err;
}

int mxfs_inode_read(struct mxfs *fs, u64 ino, struct mxfs_inode *out)
{
	struct mxfs_inode decoded;
	unsigned int offset;
	u64 block_no;
	int err;

	if (!fs || !out || !mxfs_inode_loc(&fs->layout, ino, &block_no, &offset))
		return -EINVAL;

	mutex_lock(&fs->inode_lock);
	err = mxfs_inode_allocated(fs, ino);
	if (err)
		goto out;
	err = mxfs_read_block(fs->dev, block_no, fs->inode_scratch);
	if (err)
		goto out;
	mxfs_inode_decode(fs->inode_scratch + offset, &decoded);
	err = mxfs_inode_validate(&decoded, &fs->layout);
	if (!err && ino == MXFS_ROOT_INO &&
	    ((decoded.mode & MXFS_MODE_TYPE) != MXFS_MODE_DIR ||
	     decoded.nlink < MXFS_ROOT_NLINK))
		err = -EINVAL;
	if (!err)
		*out = decoded;
out:
	mutex_unlock(&fs->inode_lock);
	return err;
}

int mxfs_inode_write(struct mxfs *fs, u64 ino, const struct mxfs_inode *inode)
{
	struct mxfs_inode current;
	unsigned int offset;
	u64 block_no;
	int err;

	if (!fs || !inode || !mxfs_inode_loc(&fs->layout, ino, &block_no, &offset))
		return -EINVAL;
	err = mxfs_inode_validate(inode, &fs->layout);
	if (err)
		return err;
	if (ino == MXFS_ROOT_INO &&
	    ((inode->mode & MXFS_MODE_TYPE) != MXFS_MODE_DIR ||
	     inode->nlink < MXFS_ROOT_NLINK))
		return -EINVAL;

	mutex_lock(&fs->inode_lock);
	err = mxfs_inode_allocated(fs, ino);
	if (err)
		goto out;
	err = mxfs_read_block(fs->dev, block_no, fs->inode_scratch);
	if (err)
		goto out;
	mxfs_inode_decode(fs->inode_scratch + offset, &current);
	err = mxfs_inode_validate(&current, &fs->layout);
	if (err)
		goto out;
	if ((current.mode & MXFS_MODE_TYPE) != (inode->mode & MXFS_MODE_TYPE)) {
		err = -EINVAL;
		goto out;
	}
	mxfs_inode_encode(fs->inode_scratch + offset, inode);
	err = sync_inode_block(fs, block_no);
out:
	mutex_unlock(&fs->inode_lock);
	return err;
}

int mxfs_inode_delete(struct mxfs *fs, u64 ino)
{
	struct mxfs_inode current;
	unsigned int offset;
	u64 block_no;
	int err;

	if (!fs || ino <= MXFS_ROOT_INO ||
	    !mxfs_inode_loc(&fs->layout, ino, &block_no, &offset))
		return -EINVAL;

	mutex_lock(&fs->inode_lock);
	err = mxfs_inode_allocated(fs, ino);
	if (err == -ENOENT)
		err = -EINVAL;
	if (err)
		goto out;
	err = mxfs_read_block(fs->dev, block_no, fs->inode_scratch);
	if (err)
		goto out;
	mxfs_inode_decode(fs->inode_scratch + offset, &current);
	err = mxfs_inode_validate(&current, &fs->layout);
	if (err)
		goto out;
	if (current.blocks || current.extent_root.header.depth ||
	    current.extent_root.header.entries) {
		err = -EBUSY;
		goto out;
	}
	memset(fs->inode_scratch + offset, 0, MXFS_INODE_SIZE);
	err = sync_inode_block(fs, block_no);
	if (!err)
		err = mxfs_free_inode(fs, ino);
out:
	mutex_unlock(&fs->inode_lock);
	return err;
}
