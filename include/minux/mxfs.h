#ifndef _MINUX_MXFS_H
#define _MINUX_MXFS_H

#include <minux/mxfs_format.h>

struct block_device;

#define MXFS_SECTORS_PER_BLOCK 8U

/* 每次传输一个完整块。写入不隐式刷新，出错时可能已有部分扇区传输。 */
int mxfs_read_block(struct block_device *dev, u64 block, void *dst);
int mxfs_write_block(struct block_device *dev, u64 block, const void *src);
int mxfs_flush(struct block_device *dev);

/* 仅在校验成功后发布布局。探测不写盘、不挂载。 */
int mxfs_read_super(struct block_device *dev, struct mxfs_layout *layout);
int mxfs_probe(struct block_device *dev);

#endif
