#ifndef _MINUX_BLOCK_H
#define _MINUX_BLOCK_H

#include <minux/mutex.h>

#define BLK_SECTOR_SIZE 512U
#define BLK_CACHE_SLOTS 8U

//缓存的是扇区 512 字节
struct blk_cache_entry {
	bool valid;
	u64 sector;
	u8 data[BLK_SECTOR_SIZE];
};

/* 发布前清零，再设置容量、只读标志与回调。后端同步读写单个扇区，返回 0 或负 errno。 */
struct block_device {
	u64 sectors;
	bool read_only;
	unsigned int claimed;	/* 可写文件系统独占，避免两份位图并行分配。 */
	int (*read_sector)(struct block_device *dev, u64 sector, void *dst);
	int (*write_sector)(struct block_device *dev, u64 sector, const void *src);
	int (*flush)(struct block_device *dev);
	struct mutex lock;	/* 普通任务串行访问设备队列与缓存；启动期独占。 */
	struct blk_cache_entry cache[BLK_CACHE_SLOTS];
};

extern struct block_device *boot_disk;

/* 除启动期独占访问外，以下调用均可睡眠。整段越界或只读时不发 I/O。后端在中途报错时，前面的扇区可能已传输。 */
int blk_read(struct block_device *dev, u64 sector, size_t count, void *dst);
int blk_read_cached(struct block_device *dev, u64 sector, size_t count, void *dst);
int blk_write(struct block_device *dev, u64 sector, size_t count, const void *src);

/* 显式等待此前已完成的写入持久化。后端缺少刷新能力时返回 -ENOTSUP。 */
int blk_flush(struct block_device *dev);

#endif
