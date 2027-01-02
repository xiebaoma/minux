#ifndef _MINUX_MXFS_H
#define _MINUX_MXFS_H

#include <minux/mxfs_format.h>

struct block_device;
struct mxfs;
struct path;

struct mxfs_space {
	u64 free_blocks;
	u64 free_inodes;
};

#define MXFS_SECTORS_PER_BLOCK 8U
/* Extent 的右开终点也必须能用 u32 表示。 */
#define MXFS_MAX_FILE_SIZE (0xffffffffULL * MXFS_BLOCK_SIZE)

/* 每次传输一个完整块。写入不隐式刷新，出错时可能已有部分扇区传输。 */
int mxfs_read_block(struct block_device *dev, u64 block, void *dst);
int mxfs_write_block(struct block_device *dev, u64 block, const void *src);
int mxfs_flush(struct block_device *dev);

/* 仅在校验成功后发布布局。探测额外检查盘上根 inode，不写盘、不挂载。 */
int mxfs_read_super(struct block_device *dev, struct mxfs_layout *layout);
int mxfs_probe(struct block_device *dev);
/* 只在启动或私有测试树上挂载，成功后由挂载接管实例。 */
int mxfs_mount(struct block_device *dev, const struct path *mountpoint);

/* 调用者独占可写设备。销毁前须等待所有使用者退出，destroy(NULL) 安全。 */
int mxfs_init(struct block_device *dev, struct mxfs **out);
void mxfs_destroy(struct mxfs *fs);
/* 实例级同步：已冻结实例保持冻结并返回 -EIO，正常实例执行一次设备 Flush。 */
int mxfs_sync(struct mxfs *fs);

/* 以下空间位图操作可睡眠。分配失败时输出 0，成功时位图已刷新到设备。 */
int mxfs_alloc_block(struct mxfs *fs, u64 *block_no);
int mxfs_free_block(struct mxfs *fs, u64 block_no);
int mxfs_alloc_inode(struct mxfs *fs, u64 *ino);
int mxfs_free_inode(struct mxfs *fs, u64 ino);
int mxfs_get_space(struct mxfs *fs, struct mxfs_space *space);

/* Extent Tree 根节点与外部节点的空树初始化、显式小端编解码及本地格式校验。 */
void mxfs_extent_root_init(struct mxfs_extent_root *root);
void mxfs_extent_root_encode(u8 *dst, const struct mxfs_extent_root *root);
void mxfs_extent_root_decode(const u8 *src, struct mxfs_extent_root *root);
int mxfs_extent_root_validate(const struct mxfs_extent_root *root,
			      const struct mxfs_layout *layout);

void mxfs_extent_node_init(struct mxfs_extent_node *node);
void mxfs_extent_node_encode(u8 *dst, const struct mxfs_extent_node *node);
void mxfs_extent_node_decode(const u8 *src, struct mxfs_extent_node *node);
int mxfs_extent_node_validate(const struct mxfs_extent_node *node,
			      const struct mxfs_layout *layout);

/* 256 B 磁盘 inode 的默认初始化、显式小端编解码及元数据合法性校验。 */
int mxfs_inode_init(struct mxfs_disk_inode *inode, u32 mode);
void mxfs_inode_encode(u8 *dst, const struct mxfs_disk_inode *inode);
void mxfs_inode_decode(const u8 *src, struct mxfs_disk_inode *inode);
int mxfs_inode_validate(const struct mxfs_disk_inode *inode, const struct mxfs_layout *layout);

/*
 * 持久化 inode 对象管理（可睡眠，由实例级单把 Mutex 统一串行化位图与整块 RMW）：
 * - create：分配编号、写入初始元数据及空 Extent Tree 并 Flush；out 可为 NULL。
 * - read：校验编号与位图分配状态，解码并校验目标 256 B 槽位；未分配返回 -ENOENT。
 * - write：整块读取后仅覆盖目标 256 B 槽位并 Flush；禁止改变已有 inode 的文件类型。
 *   write 仅负责 inode 元数据落盘与本地格式校验，不修改块位图；调用方在写入非空
 *   extent_root 映射前必须先通过 mxfs_alloc_block() 完成对应数据块/索引块分配。
 * - delete：禁止释放根 inode 或仍有数据块/索引映射的 inode（-EBUSY），清零落盘后归还位图。
 */
int mxfs_inode_create(struct mxfs *fs, u32 mode, u64 *ino, struct mxfs_disk_inode *out);
int mxfs_inode_read(struct mxfs *fs, u64 ino, struct mxfs_disk_inode *out);
int mxfs_inode_write(struct mxfs *fs, u64 ino, const struct mxfs_disk_inode *inode);
int mxfs_inode_delete(struct mxfs *fs, u64 ino);

/*
 * 普通文件按字节读写，buf 为内核缓冲区。可睡眠，读空洞补零，写入按需分配。
 * 返回已读或已持久化的字节数，未取得进展时返回负 errno，EOF 和零长度返回 0。
 */
ssize_t mxfs_file_read(struct mxfs *fs, u64 ino, u64 offset, void *buf, size_t count);
ssize_t mxfs_file_write(struct mxfs *fs, u64 ino, u64 offset, const void *buf, size_t count);

#endif
