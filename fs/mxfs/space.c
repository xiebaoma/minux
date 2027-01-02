#include <minux/block.h>
#include <minux/errno.h>
#include <minux/limits.h>
#include <minux/slab.h>
#include "internal.h"

static bool occupied(const struct mxfs_bitmap *map, u64 bit)
{
	const u8 *page = map->pages[bit / MXFS_BITS_PER_BLOCK];

	return page[bit / 8 % MXFS_BLOCK_SIZE] & (1U << (bit % 8));
}

static void destroy_bitmap(struct mxfs_bitmap *map)
{
	if (!map->pages)
		return;
	u64 count = mxfs_ceil_div(map->end, MXFS_BITS_PER_BLOCK);

	for (u64 i = 0; i < count && map->pages[i]; i++)
		kfree(map->pages[i]);
	kfree(map->pages);
}

void mxfs_destroy(struct mxfs *fs)
{
	if (!fs)
		return;
	destroy_bitmap(&fs->maps[MXFS_RES_BLOCK]);
	destroy_bitmap(&fs->maps[MXFS_RES_INODE]);
	kfree(fs->scratch);
	__atomic_store_n(&fs->dev->claimed, 0, __ATOMIC_RELEASE);
	kfree(fs);
}

static int load_bitmap(struct block_device *dev, struct mxfs_bitmap *map,
		       u64 start, u64 first, u64 end)
{
	u64 count = mxfs_ceil_div(end, MXFS_BITS_PER_BLOCK);

	map->start = start;
	map->first = map->next = first;
	map->end = end;
	if (count > SIZE_MAX / sizeof(*map->pages))
		return -ENOMEM;
	map->pages = kzalloc(count * sizeof(*map->pages));
	if (!map->pages)
		return -ENOMEM;
	for (u64 i = 0; i < count; i++) {
		map->pages[i] = kmalloc(MXFS_BLOCK_SIZE);
		if (!map->pages[i])
			return -ENOMEM;
		int err = mxfs_read_block(dev, start + i, map->pages[i]);
		if (err)
			return err;
		for (unsigned int j = 0; j < MXFS_BITS_PER_BLOCK; j++) {
			u64 bit = i * MXFS_BITS_PER_BLOCK + j;

			if (occupied(map, bit))
				continue;
			if (bit < first || bit >= end)
				return -EINVAL;
			map->free++;
		}
	}
	return 0;
}

int mxfs_init(struct block_device *dev, struct mxfs **out)
{
	struct mxfs_layout layout;
	struct mxfs *fs;
	int err;

	if (!out)
		return -EINVAL;
	*out = NULL;
	if (!dev || !dev->read_sector)
		return -EINVAL;
	if (dev->read_only || !dev->write_sector)
		return -EROFS;
	if (!dev->flush)
		return -ENOTSUP;
	fs = kzalloc(sizeof(*fs));
	if (!fs)
		return -ENOMEM;
	if (__atomic_exchange_n(&dev->claimed, 1, __ATOMIC_ACQUIRE)) {
		kfree(fs);
		return -EBUSY;
	}
	fs->dev = dev;
	err = mxfs_read_super(dev, &layout);
	if (err)
		goto fail;
	fs->layout = layout;
	mutex_init(&fs->lock);
	INIT_LIST_HEAD(&fs->nodes);
	fs->scratch = kmalloc(MXFS_BLOCK_SIZE);
	if (!fs->scratch) {
		err = -ENOMEM;
		goto fail;
	}
	err = load_bitmap(dev, &fs->maps[MXFS_RES_BLOCK], layout.block_bitmap_start,
			  layout.data_start, layout.block_count);
	if (err)
		goto fail;
	err = load_bitmap(dev, &fs->maps[MXFS_RES_INODE], layout.inode_bitmap_start,
			  MXFS_ROOT_INO, layout.inode_count);
	if (err)
		goto fail;
	err = mxfs_validate_root_inode(dev, &layout, fs->scratch, false);
	if (err)
		goto fail;
	*out = fs;
	return 0;
fail:
	mxfs_destroy(fs);
	return err;
}

static u64 next_bit(const struct mxfs_bitmap *map, u64 bit)
{
	return bit + 1 == map->end ? map->first : bit + 1;
}

/* 持锁调用。只修改临时副本，刷新成功后才发布位图、计数和游标。 */
static int commit_bit(struct mxfs *fs, enum mxfs_resource kind, u64 bit, bool allocate)
{
	struct mxfs_bitmap *map = &fs->maps[kind];
	u64 index = bit / MXFS_BITS_PER_BLOCK;
	unsigned int byte = bit / 8 % MXFS_BLOCK_SIZE;
	u8 *page = map->pages[index];
	int err;

	if (allocate && kind == MXFS_RES_BLOCK) {
		memset(fs->scratch, 0, MXFS_BLOCK_SIZE);
		err = mxfs_write_locked(fs, bit, fs->scratch, false);
		if (err)
			return err;
	}
	memcpy(fs->scratch, page, MXFS_BLOCK_SIZE);
	/* 调用者已确认分配时原位为 0、释放时原位为 1。 */
	fs->scratch[byte] ^= 1U << (bit % 8);
	err = mxfs_write_locked(fs, map->start + index, fs->scratch, true);
	if (err)
		return err;

	page[byte] = fs->scratch[byte];
	if (allocate) {
		map->free--;
		map->next = next_bit(map, bit);
	} else {
		map->free++;
	}
	return 0;
}

static int allocate_locked(struct mxfs *fs, enum mxfs_resource kind, u64 *number)
{
	struct mxfs_bitmap *map = &fs->maps[kind];
	u64 bit;
	int err;

	*number = 0;
	if (fs->failed)
		return -EIO;
	if (!map->free)
		return -ENOSPC;
	bit = map->next;
	while (occupied(map, bit)) {
		bit = next_bit(map, bit);
		if (bit == map->next) {
			/* 空闲计数与位图矛盾。 */
			fs->failed = true;
			return -EIO;
		}
	}
	err = commit_bit(fs, kind, bit, true);
	if (!err)
		*number = kind == MXFS_RES_INODE ? bit + 1 : bit;
	return err;
}

static int release_locked(struct mxfs *fs, enum mxfs_resource kind, u64 bit)
{
	struct mxfs_bitmap *map = &fs->maps[kind];

	if (fs->failed)
		return -EIO;
	if (bit < map->first || bit >= map->end || !occupied(map, bit))
		return -EINVAL;
	return commit_bit(fs, kind, bit, false);
}

int mxfs_alloc_block_locked(struct mxfs *fs, u64 *block_no)
{
	return allocate_locked(fs, MXFS_RES_BLOCK, block_no);
}

int mxfs_free_block_locked(struct mxfs *fs, u64 block_no)
{
	return release_locked(fs, MXFS_RES_BLOCK, block_no);
}

int mxfs_alloc_inode_locked(struct mxfs *fs, u64 *ino)
{
	return allocate_locked(fs, MXFS_RES_INODE, ino);
}

int mxfs_free_inode_locked(struct mxfs *fs, u64 ino)
{
	return ino ? release_locked(fs, MXFS_RES_INODE, ino - 1) : -EINVAL;
}

/* 调用者已经校验数据区边界，位图常驻内存。 */
bool mxfs_blocks_allocated_locked(const struct mxfs *fs, u64 start, u32 length)
{
	for (u32 i = 0; i < length; i++)
		if (!occupied(&fs->maps[MXFS_RES_BLOCK], start + i))
			return false;
	return true;
}

int mxfs_inode_allocated_locked(const struct mxfs *fs, u64 ino)
{
	const struct mxfs_bitmap *map = &fs->maps[MXFS_RES_INODE];

	if (fs->failed)
		return -EIO;
	if (ino < MXFS_ROOT_INO || ino > map->end)
		return -EINVAL;
	return occupied(map, ino - 1) ? 0 : -ENOENT;
}

static int allocate(struct mxfs *fs, enum mxfs_resource kind, u64 *number)
{
	int err;

	if (!number)
		return -EINVAL;
	*number = 0;
	if (!fs)
		return -EINVAL;
	mutex_lock(&fs->lock);
	err = allocate_locked(fs, kind, number);
	mutex_unlock(&fs->lock);
	return err;
}

static int release(struct mxfs *fs, enum mxfs_resource kind, u64 bit)
{
	int err;

	if (!fs)
		return -EINVAL;
	mutex_lock(&fs->lock);
	err = release_locked(fs, kind, bit);
	mutex_unlock(&fs->lock);
	return err;
}

int mxfs_alloc_block(struct mxfs *fs, u64 *block_no)
{
	return allocate(fs, MXFS_RES_BLOCK, block_no);
}

int mxfs_free_block(struct mxfs *fs, u64 block_no)
{
	return release(fs, MXFS_RES_BLOCK, block_no);
}

int mxfs_alloc_inode(struct mxfs *fs, u64 *ino)
{
	return allocate(fs, MXFS_RES_INODE, ino);
}

int mxfs_free_inode(struct mxfs *fs, u64 ino)
{
	return ino ? release(fs, MXFS_RES_INODE, ino - 1) : -EINVAL;
}

int mxfs_get_space(struct mxfs *fs, struct mxfs_space *space)
{
	int err = 0;

	if (!fs || !space)
		return -EINVAL;
	mutex_lock(&fs->lock);
	if (fs->failed) {
		err = -EIO;
	} else {
		space->free_blocks = fs->maps[MXFS_RES_BLOCK].free;
		space->free_inodes = fs->maps[MXFS_RES_INODE].free;
	}
	mutex_unlock(&fs->lock);
	return err;
}
