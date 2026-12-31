#include <minux/block.h>
#include <minux/errno.h>
#include <minux/printk.h>
#include <minux/slab.h>
#include "internal.h"

static int mxfs_decode_super(const u8 *buf, struct mxfs_layout *layout)
{
	u32 version = mxfs_get_le32(buf + MXFS_SB_VERSION);

	if (mxfs_get_le32(buf + MXFS_SB_MAGIC) != MXFS_MAGIC) {
		if (mxfs_zero_bytes(buf, MXFS_BLOCK_SIZE)) {
			pr_info("mxfs: blank superblock\n");
			return -ENOENT;
		}
		pr_warn("mxfs: bad magic (not MXFS)\n");
		return -ENODEV;
	}
	if (version != MXFS_VERSION) {
		pr_warn("mxfs: unsupported version %u\n", version);
		return -ENOTSUP;
	}
	if (mxfs_get_le32(buf + MXFS_SB_BLOCK_SIZE) != MXFS_BLOCK_SIZE) {
		pr_warn("mxfs: invalid block size\n");
		return -EINVAL;
	}
	if (mxfs_get_le32(buf + MXFS_SB_INODE_SIZE) != MXFS_INODE_SIZE) {
		pr_warn("mxfs: invalid inode size\n");
		return -EINVAL;
	}
	if (mxfs_get_le64(buf + MXFS_SB_ROOT_INO) != MXFS_ROOT_INO) {
		pr_warn("mxfs: invalid root inode\n");
		return -EINVAL;
	}
	layout->block_count = mxfs_get_le64(buf + MXFS_SB_BLOCK_COUNT);
	layout->inode_count = mxfs_get_le64(buf + MXFS_SB_INODE_COUNT);
	layout->block_bitmap_start = mxfs_get_le64(buf + MXFS_SB_BLOCK_BITMAP_START);
	layout->inode_bitmap_start = mxfs_get_le64(buf + MXFS_SB_INODE_BITMAP_START);
	layout->inode_table_start = mxfs_get_le64(buf + MXFS_SB_INODE_TABLE_START);
	layout->data_start = mxfs_get_le64(buf + MXFS_SB_DATA_START);
	return 0;
}

static int mxfs_validate_super(const struct mxfs_layout *layout, u64 blocks)
{
	struct mxfs_layout expected;

	/* 只用设备容量和盘上的 inode 数推导边界，不在不可信的起始块号上做加法。 */
	if (layout->block_count != blocks ||
	    !mxfs_compute_layout(blocks, layout->inode_count, &expected)) {
		pr_warn("mxfs: invalid block or inode count\n");
		return -EINVAL;
	}
	if (layout->block_bitmap_start != expected.block_bitmap_start ||
	    layout->inode_bitmap_start != expected.inode_bitmap_start ||
	    layout->inode_table_start != expected.inode_table_start ||
	    layout->data_start != expected.data_start) {
		pr_warn("mxfs: invalid region layout\n");
		return -EINVAL;
	}
	return 0;
}

int mxfs_read_super(struct block_device *dev, struct mxfs_layout *layout)
{
	struct mxfs_layout decoded;
	u8 *buf;
	int err;

	if (!dev || !layout)
		return -EINVAL;
	if (!dev->sectors || dev->sectors % MXFS_SECTORS_PER_BLOCK) {
		pr_warn("mxfs: invalid device capacity\n");
		return -EINVAL;
	}
	buf = kmalloc(MXFS_BLOCK_SIZE);
	if (!buf) {
		pr_warn("mxfs: cannot allocate superblock buffer\n");
		return -ENOMEM;
	}
	err = mxfs_read_block(dev, 0, buf);
	if (err)
		pr_warn("mxfs: superblock read failed (%d)\n", err);
	else
		err = mxfs_decode_super(buf, &decoded);
	kfree(buf);
	if (err)
		return err;
	err = mxfs_validate_super(&decoded, dev->sectors / MXFS_SECTORS_PER_BLOCK);
	if (!err)
		*layout = decoded;
	return err;
}

int mxfs_probe(struct block_device *dev)
{
	struct mxfs_layout layout;
	u8 *buf;
	int err = mxfs_read_super(dev, &layout);

	if (err)
		return err;
	buf = kmalloc(MXFS_BLOCK_SIZE);
	if (!buf) {
		pr_warn("mxfs: cannot allocate inode buffer\n");
		return -ENOMEM;
	}
	err = mxfs_validate_root_inode(dev, &layout, buf, true);
	kfree(buf);
	if (err)
		return err;
	pr_info("mxfs: v%u blocks=%llu inodes=%llu block_size=%u inode_size=%u root_ino=%u\n",
		MXFS_VERSION, layout.block_count, layout.inode_count,
		MXFS_BLOCK_SIZE, MXFS_INODE_SIZE, MXFS_ROOT_INO);
	pr_info("mxfs: block_bitmap=%llu inode_bitmap=%llu inode_table=%llu data_start=%llu data_blocks=%llu\n",
		layout.block_bitmap_start, layout.inode_bitmap_start, layout.inode_table_start,
		layout.data_start, layout.block_count - layout.data_start);
	return 0;
}
