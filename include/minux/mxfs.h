#ifndef _MINUX_MXFS_H
#define _MINUX_MXFS_H

#include <minux/mxfs_format.h>

struct block_device;
struct mxfs;

struct mxfs_space {
	u64 free_blocks;
	u64 free_inodes;
};

#define MXFS_SECTORS_PER_BLOCK 8U

/* 每次传输一个完整块。写入不隐式刷新，出错时可能已有部分扇区传输。 */
int mxfs_read_block(struct block_device *dev, u64 block, void *dst);
int mxfs_write_block(struct block_device *dev, u64 block, const void *src);
int mxfs_flush(struct block_device *dev);

/* 仅在校验成功后发布布局。探测不写盘、不挂载。 */
int mxfs_read_super(struct block_device *dev, struct mxfs_layout *layout);
int mxfs_probe(struct block_device *dev);

/* 调用者独占可写设备。销毁前须等待所有使用者退出，destroy(NULL) 安全。 */
int mxfs_init(struct block_device *dev, struct mxfs **out);
void mxfs_destroy(struct mxfs *fs);

/* 以下操作可睡眠。分配失败时输出 0，成功时位图已刷新到设备。 */
int mxfs_alloc_block(struct mxfs *fs, u64 *block_no);
int mxfs_free_block(struct mxfs *fs, u64 block_no);
int mxfs_alloc_inode(struct mxfs *fs, u64 *ino);
int mxfs_free_inode(struct mxfs *fs, u64 ino);
int mxfs_get_space(struct mxfs *fs, struct mxfs_space *space);

#endif
