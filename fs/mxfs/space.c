#include <minux/block.h>
#include <minux/errno.h>
#include <minux/limits.h>
#include <minux/mutex.h>
#include <minux/mxfs.h>
#include <minux/slab.h>
#include <minux/string.h>

enum resource { BLOCK, INODE, NR_BITMAPS };

/* 两张位图内部统一使用从 0 开始的位号，可分配区间为 [first, end)。 */
struct bitmap {
	u8 **pages;
	u64 start;	/* 位图在设备上的起始块号 */
	u64 first, end;
	u64 next, free;
};

struct mxfs {
	struct block_device *dev;
	struct mutex lock;
	struct bitmap maps[NR_BITMAPS];
	u8 *scratch;
	bool failed;
};

static bool occupied(const struct bitmap *map, u64 bit)
{
	const u8 *page = map->pages[bit / MXFS_BITS_PER_BLOCK];

	return page[bit / 8 % MXFS_BLOCK_SIZE] & (1U << (bit % 8));
}

static void destroy_bitmap(struct bitmap *map)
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
	destroy_bitmap(&fs->maps[BLOCK]);
	destroy_bitmap(&fs->maps[INODE]);
	kfree(fs->scratch);
	kfree(fs);
}

static int load_bitmap(struct block_device *dev, struct bitmap *map,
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
	err = mxfs_read_super(dev, &layout);
	if (err)
		return err;
	fs = kzalloc(sizeof(*fs));
	if (!fs)
		return -ENOMEM;
	fs->dev = dev;
	mutex_init(&fs->lock);
	fs->scratch = kmalloc(MXFS_BLOCK_SIZE);
	if (!fs->scratch) {
		err = -ENOMEM;
		goto fail;
	}
	err = load_bitmap(dev, &fs->maps[BLOCK], layout.block_bitmap_start,
			  layout.data_start, layout.block_count);
	if (err)
		goto fail;
	err = load_bitmap(dev, &fs->maps[INODE], layout.inode_bitmap_start,
			  MXFS_ROOT_INO, layout.inode_count);
	if (err)
		goto fail;
	*out = fs;
	return 0;
fail:
	mxfs_destroy(fs);
	return err;
}

static u64 next_bit(const struct bitmap *map, u64 bit)
{
	return bit + 1 == map->end ? map->first : bit + 1;
}

/* 持锁调用。只修改临时副本，刷新成功后才发布位图、计数和游标。 */
static int commit_bit(struct mxfs *fs, enum resource kind, u64 bit, bool allocate)
{
	struct bitmap *map = &fs->maps[kind];
	u64 index = bit / MXFS_BITS_PER_BLOCK;
	unsigned int byte = bit / 8 % MXFS_BLOCK_SIZE;
	u8 *page = map->pages[index];
	int err;

	if (allocate && kind == BLOCK) {
		memset(fs->scratch, 0, MXFS_BLOCK_SIZE);
		err = mxfs_write_block(fs->dev, bit, fs->scratch);
		if (err)
			goto fail;
	}
	memcpy(fs->scratch, page, MXFS_BLOCK_SIZE);
	/* 调用者已确认分配时原位为 0、释放时原位为 1。 */
	fs->scratch[byte] ^= 1U << (bit % 8);
	err = mxfs_write_block(fs->dev, map->start + index, fs->scratch);
	if (err)
		goto fail;
	err = mxfs_flush(fs->dev);
	if (err)
		goto fail;

	page[byte] = fs->scratch[byte];
	if (allocate) {
		map->free--;
		map->next = next_bit(map, bit);
	} else {
		map->free++;
	}
	return 0;
fail:
	/* 部分扇区可能已经落盘，不能再依据内存副本分配或回收。 */
	fs->failed = true;
	return err;
}

static int allocate(struct mxfs *fs, enum resource kind, u64 *number)
{
	struct bitmap *map;
	u64 bit;
	int err;

	if (!number)
		return -EINVAL;
	*number = 0;
	if (!fs)
		return -EINVAL;
	map = &fs->maps[kind];
	mutex_lock(&fs->lock);
	if (fs->failed) {
		err = -EIO;
		goto out;
	}
	if (!map->free) {
		err = -ENOSPC;
		goto out;
	}
	bit = map->next;
	while (occupied(map, bit)) {
		bit = next_bit(map, bit);
		if (bit == map->next) {
			/* 空闲计数与位图矛盾。 */
			fs->failed = true;
			err = -EIO;
			goto out;
		}
	}
	err = commit_bit(fs, kind, bit, true);
	if (!err)
		*number = kind == INODE ? bit + 1 : bit;
out:
	mutex_unlock(&fs->lock);
	return err;
}

static int release(struct mxfs *fs, enum resource kind, u64 bit)
{
	struct bitmap *map;
	int err;

	if (!fs)
		return -EINVAL;
	map = &fs->maps[kind];
	mutex_lock(&fs->lock);
	if (fs->failed)
		err = -EIO;
	else if (bit < map->first || bit >= map->end || !occupied(map, bit))
		err = -EINVAL;
	else
		err = commit_bit(fs, kind, bit, false);
	mutex_unlock(&fs->lock);
	return err;
}

int mxfs_alloc_block(struct mxfs *fs, u64 *block_no)
{
	return allocate(fs, BLOCK, block_no);
}

int mxfs_free_block(struct mxfs *fs, u64 block_no)
{
	return release(fs, BLOCK, block_no);
}

int mxfs_alloc_inode(struct mxfs *fs, u64 *ino)
{
	return allocate(fs, INODE, ino);
}

int mxfs_free_inode(struct mxfs *fs, u64 ino)
{
	return ino ? release(fs, INODE, ino - 1) : -EINVAL;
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
		space->free_blocks = fs->maps[BLOCK].free;
		space->free_inodes = fs->maps[INODE].free;
	}
	mutex_unlock(&fs->lock);
	return err;
}
