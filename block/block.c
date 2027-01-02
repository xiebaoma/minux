#include <minux/block.h>
#include <minux/errno.h>
#include <minux/irq.h>
#include <minux/limits.h>
#include <minux/string.h>
#include <minux/task.h>

/* 单核启动任务只在独占探测和自测阶段访问设备，不能等待 Mutex。
 * 运行期用设备锁保护同一队列及扇区缓存，轮询期间允许时钟抢占。 */
static bool boot_context(void)
{
	struct task_struct *task = task_current();

	return !task || !task->pid;
}

static bool lock_device(struct block_device *dev, unsigned long *irq)
{
	if (!boot_context()) {
		mutex_lock(&dev->lock);
		return true;
	}
	*irq = arch_local_irq_save();
	if (!dev->lock.owner)
		return true;
	arch_local_irq_restore(*irq);
	return false;
}

static void unlock_device(struct block_device *dev, unsigned long irq)
{
	if (boot_context())
		arch_local_irq_restore(irq);
	else
		mutex_unlock(&dev->lock);
}

static bool valid_range(const struct block_device *dev, u64 sector, size_t count,
			const void *buf)
{
	return dev && dev->read_sector && (buf || !count) &&
	       count <= SIZE_MAX / BLK_SECTOR_SIZE &&
	       sector <= dev->sectors && count <= dev->sectors - sector;
}

static int read_cached_sector(struct block_device *dev, u64 sector, void *dst)
{
	size_t slot = sector % BLK_CACHE_SLOTS;
	struct blk_cache_entry *entry = &dev->cache[slot];

	if (!entry->valid || entry->sector != sector) {
		entry->valid = false;
		int err = dev->read_sector(dev, sector, entry->data);
		if (err)
			return err;
		entry->sector = sector;
		entry->valid = true;
	}
	memcpy(dst, entry->data, BLK_SECTOR_SIZE);
	return 0;
}

static int read_sectors(struct block_device *dev, u64 sector, size_t count, void *dst,
			bool cached)
{
	u8 *buf = dst;

	if (!valid_range(dev, sector, count, dst))
		return -EINVAL;

	for (size_t i = 0; i < count; i++, buf += BLK_SECTOR_SIZE) {
		unsigned long irq = 0;

		if (!lock_device(dev, &irq))
			return -EBUSY;
		int err = cached ? read_cached_sector(dev, sector + i, buf) :
				   dev->read_sector(dev, sector + i, buf);
		unlock_device(dev, irq);
		if (err)
			return err;
	}
	return 0;
}

static int write_sector_locked(struct block_device *dev, u64 sector, const void *src)
{
	size_t slot = sector % BLK_CACHE_SLOTS;
	struct blk_cache_entry *entry = &dev->cache[slot];
	bool cached = entry->valid && entry->sector == sector;

	if (cached)
		entry->valid = false;
	int err = dev->write_sector(dev, sector, src);
	if (err)
		return err;
	if (cached) {
		memcpy(entry->data, src, BLK_SECTOR_SIZE);
		entry->valid = true;
	}
	return 0;
}

int blk_read(struct block_device *dev, u64 sector, size_t count, void *dst)
{
	return read_sectors(dev, sector, count, dst, false);
}

int blk_read_cached(struct block_device *dev, u64 sector, size_t count, void *dst)
{
	return read_sectors(dev, sector, count, dst, true);
}

int blk_write(struct block_device *dev, u64 sector, size_t count, const void *src)
{
	const u8 *buf = src;

	if (!valid_range(dev, sector, count, src))
		return -EINVAL;
	if (dev->read_only || !dev->write_sector)
		return -EROFS;

	//每次写入一个扇区
	for (size_t i = 0; i < count; i++, buf += BLK_SECTOR_SIZE) {
		unsigned long irq = 0;

		if (!lock_device(dev, &irq))
			return -EBUSY;
		int err = write_sector_locked(dev, sector + i, buf);
		unlock_device(dev, irq);
		if (err)
			return err;
	}
	return 0;
}

int blk_flush(struct block_device *dev)
{
	if (!dev || !dev->read_sector)
		return -EINVAL;
	if (!dev->flush)
		return -ENOTSUP;

	unsigned long irq = 0;
	if (!lock_device(dev, &irq))
		return -EBUSY;
	int err = dev->flush(dev);
	unlock_device(dev, irq);
	return err;
}
