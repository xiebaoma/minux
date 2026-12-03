#ifndef _EXT2_INTERNAL_H
#define _EXT2_INTERNAL_H

#include <minux/types.h>

struct block_device;
struct ext2_node;

struct ext2_fs {
	struct block_device *dev;
	u32 blocks, inodes, first_block, block_size;
	u32 blocks_per_group, inodes_per_group, inode_size;
	bool filetype;
	struct ext2_node *nodes;
};

/*
 * 按卷内字节偏移写入。调用者串行化同一卷上的写入。
 * 后端报错时返回原错误，此前的扇区可能已写入。
 */
int ext2_write_bytes(const struct ext2_fs *fs, u64 pos, const void *src, size_t count);

#endif
