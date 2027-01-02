#include <minux/block.h>
#include <minux/errno.h>
#include "internal.h"

_Static_assert(MXFS_BLOCK_SIZE == MXFS_SECTORS_PER_BLOCK * BLK_SECTOR_SIZE,
	       "MXFS v1 requires 512-byte sectors");

/* 先按整块检查容量，保证换算扇区号时不会溢出。 */
static bool valid_block(const struct block_device *dev, u64 block)
{
	return dev && block < dev->sectors / MXFS_SECTORS_PER_BLOCK;
}

int mxfs_read_block(struct block_device *dev, u64 block, void *dst)
{
	if (!valid_block(dev, block))
		return -EINVAL;
	return blk_read(dev, block * MXFS_SECTORS_PER_BLOCK, MXFS_SECTORS_PER_BLOCK, dst);
}

int mxfs_write_block(struct block_device *dev, u64 block, const void *src)
{
	if (!valid_block(dev, block))
		return -EINVAL;
	return blk_write(dev, block * MXFS_SECTORS_PER_BLOCK, MXFS_SECTORS_PER_BLOCK, src);
}

int mxfs_flush(struct block_device *dev)
{
	return blk_flush(dev);
}

/* 设备可能只写完部分扇区。写入或刷新失败后，禁止再依据内存状态修改磁盘。 */
int mxfs_flush_locked(struct mxfs *fs)
{
	int err = mxfs_flush(fs->dev);

	if (err)
		fs->failed = true;
	return err;
}

int mxfs_sync_locked(struct mxfs *fs)
{
	if (fs->failed)
		return -EIO;
	return mxfs_flush_locked(fs);
}

int mxfs_sync(struct mxfs *fs)
{
	int err;

	if (!fs)
		return -EINVAL;
	mutex_lock(&fs->lock);
	err = mxfs_sync_locked(fs);
	mutex_unlock(&fs->lock);
	return err;
}

int mxfs_write_locked(struct mxfs *fs, u64 block, const void *buf, bool sync)
{
	int err = mxfs_write_block(fs->dev, block, buf);

	if (err)
		fs->failed = true;
	if (err || !sync)
		return err;
	return mxfs_flush_locked(fs);
}
