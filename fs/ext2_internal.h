#ifndef _EXT2_INTERNAL_H
#define _EXT2_INTERNAL_H

#include <minux/types.h>

struct block_device;
struct ext2_node;
struct inode;

struct ext2_fs {
	struct block_device *dev;
	u32 blocks, inodes, first_block, block_size;
	u32 blocks_per_group, inodes_per_group, inode_size, first_ino;
	bool filetype, writable, write_failed;
	struct ext2_node *nodes;
};

int ext2_read_super(struct ext2_fs *fs);
int ext2_mount_writable(struct block_device *dev, struct inode **out);

/*
 * 按卷内字节偏移写入。调用者串行化同一卷上的写入。
 * 后端报错时返回原错误，此前的扇区可能已写入。
 */
int ext2_write_bytes(const struct ext2_fs *fs, u64 pos, const void *src, size_t count);

/* 分配和回收更新位图与空闲计数。调用者串行化写入，并管理磁盘上的引用。 */
int ext2_alloc_block(struct ext2_fs *fs, u32 *out);
int ext2_free_block(struct ext2_fs *fs, u32 block);
int ext2_alloc_inode(struct ext2_fs *fs, u32 *out);
int ext2_free_inode(struct ext2_fs *fs, u32 ino);

#endif
