/* MXFS v1 磁盘格式，内核和宿主机 mkfs.mxfs 共用。 */
#ifndef _MINUX_MXFS_FORMAT_H
#define _MINUX_MXFS_FORMAT_H

#if __STDC_HOSTED__
#include <stdbool.h>
#include <stdint.h>
typedef uint64_t u64;
#else
#include <minux/types.h>
#endif

#define MXFS_MAGIC             0x5346584dU  /* "MXFS" */
#define MXFS_VERSION           1U
#define MXFS_BLOCK_SIZE        4096U
#define MXFS_INODE_SIZE        256U
#define MXFS_ROOT_INO          1U
#define MXFS_BITS_PER_BLOCK    (MXFS_BLOCK_SIZE * 8)
#define MXFS_INODES_PER_BLOCK  (MXFS_BLOCK_SIZE / MXFS_INODE_SIZE)

/* Block 0 内的字节偏移。前四项为小端 u32，其后为小端 u64。 */
enum {
	MXFS_SB_MAGIC              = 0,
	MXFS_SB_VERSION            = 4,
	MXFS_SB_BLOCK_SIZE         = 8,
	MXFS_SB_INODE_SIZE         = 12,
	MXFS_SB_BLOCK_COUNT        = 16,
	MXFS_SB_INODE_COUNT        = 24,
	MXFS_SB_BLOCK_BITMAP_START = 32,
	MXFS_SB_INODE_BITMAP_START = 40,
	MXFS_SB_INODE_TABLE_START  = 48,
	MXFS_SB_DATA_START         = 56,
	MXFS_SB_ROOT_INO           = 64,
	MXFS_SB_RESERVED           = 72,
};

/* 仅供内存使用。所有起始位置都是从盘首算起的绝对块号。 */
struct mxfs_layout {
	u64 block_count;
	u64 inode_count;
	u64 block_bitmap_start;
	u64 inode_bitmap_start;
	u64 inode_table_start;
	u64 data_start;
};

static inline u64 mxfs_ceil_div(u64 n, unsigned int d)
{
	return n / d + (n % d != 0);
}

static inline bool mxfs_compute_layout(u64 blocks, u64 inodes, struct mxfs_layout *layout)
{
	/* 先除再加。即使两个计数均为 u64 最大值，三个区域各自也不超过 2^60 块。 */
	u64 block_bitmap = mxfs_ceil_div(blocks, MXFS_BITS_PER_BLOCK);
	u64 inode_bitmap = mxfs_ceil_div(inodes, MXFS_BITS_PER_BLOCK);
	u64 inode_table = mxfs_ceil_div(inodes, MXFS_INODES_PER_BLOCK);

	layout->block_count = blocks;
	layout->inode_count = inodes;
	layout->block_bitmap_start = 1;
	layout->inode_bitmap_start = layout->block_bitmap_start + block_bitmap;
	layout->inode_table_start = layout->inode_bitmap_start + inode_bitmap;
	layout->data_start = layout->inode_table_start + inode_table;
	return inodes >= MXFS_ROOT_INO && layout->data_start < blocks;
}

#endif
