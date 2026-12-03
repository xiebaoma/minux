#include <minux/block.h>
#include <minux/byteorder.h>
#include <minux/errno.h>
#include <minux/string.h>
#include "../fs/ext2_internal.h"
#include "test.h"

#define SUPER_SECTOR (1024 / BLK_SECTOR_SIZE)
#define TEST_BLOCK_SIZE 1024U

struct copied_sector {
	u64 number;
	u8 data[BLK_SECTOR_SIZE];
};

/* 超级块、组描述符和两个位图最多改写六个扇区。 */
static struct {
	struct block_device dev;
	struct copied_sector sectors[6];
	unsigned int used, writes, fail_at;
	bool fail_rollback;
} disk;

static struct copied_sector *find_copy(u64 sector)
{
	for (unsigned int i = 0; i < disk.used; i++)
		if (disk.sectors[i].number == sector)
			return &disk.sectors[i];
	return NULL;
}

static int read_sector(struct block_device *dev, u64 sector, void *dst)
{
	struct copied_sector *copy = find_copy(sector);

	(void)dev;
	if (!copy)
		return blk_read(boot_disk, sector, 1, dst);
	memcpy(dst, copy->data, BLK_SECTOR_SIZE);
	return 0;
}

static int write_sector(struct block_device *dev, u64 sector, const void *src)
{
	struct copied_sector *copy = find_copy(sector);

	(void)dev;
	disk.writes++;
	if (disk.fail_rollback && disk.writes == disk.fail_at + 1)
		return -EIO;
	if (!copy) {
		if (disk.used == sizeof(disk.sectors) / sizeof(disk.sectors[0]))
			return -EIO;
		copy = &disk.sectors[disk.used++];
		copy->number = sector;
	}
	memcpy(copy->data, src, BLK_SECTOR_SIZE);
	/* 模拟落盘后仍向上层报告错误的写入。 */
	return disk.writes == disk.fail_at ? -EIO : 0;
}

static bool matches_origin(void)
{
	u8 original[BLK_SECTOR_SIZE];

	for (unsigned int i = 0; i < disk.used; i++)
		if (blk_read(boot_disk, disk.sectors[i].number, 1, original) ||
		    memcmp(original, disk.sectors[i].data, sizeof(original)))
			return false;
	return true;
}

static u32 disk_u32(const u8 *p)
{
	u32 value;

	memcpy(&value, p, sizeof(value));
	return le32_to_cpu(value);
}

static u16 disk_u16(const u8 *p)
{
	u16 value;

	memcpy(&value, p, sizeof(value));
	return le16_to_cpu(value);
}

static bool counts_match(u64 desc_sector, bool inode, u32 expected)
{
	u8 buf[BLK_SECTOR_SIZE];

	return !blk_read(&disk.dev, SUPER_SECTOR, 1, buf) &&
	       disk_u32(buf + (inode ? 16 : 12)) == expected &&
	       !blk_read(&disk.dev, desc_sector, 1, buf) &&
	       disk_u16(buf + (inode ? 14 : 12)) == expected;
}

static void test_capacity(struct ext2_fs *fs, bool inode)
{
	int (*allocate)(struct ext2_fs *, u32 *) = inode ? ext2_alloc_inode : ext2_alloc_block;
	int (*release)(struct ext2_fs *, u32) = inode ? ext2_free_inode : ext2_free_block;
	u32 first = inode ? 1 : fs->first_block;
	u32 end = inode ? fs->inodes + 1 : fs->blocks;
	u64 desc_sector = (u64)(fs->first_block + 1) * fs->block_size / BLK_SECTOR_SIZE;
	u8 desc[BLK_SECTOR_SIZE], original[TEST_BLOCK_SIZE];

	int err = blk_read(boot_disk, desc_sector, 1, desc);
	check(!err, "ext2 allocation: read the original group descriptor");
	if (err)
		return;
	u64 bitmap_sector = (u64)disk_u32(desc + (inode ? 4 : 0)) * TEST_BLOCK_SIZE / BLK_SECTOR_SIZE;
	u16 initial_free = disk_u16(desc + (inode ? 14 : 12));
	err = blk_read(boot_disk, bitmap_sector, sizeof(original) / BLK_SECTOR_SIZE, original);
	check(!err && initial_free, "ext2 allocation: read a bitmap with free entries");
	if (err || !initial_free)
		return;

	u8 expected[TEST_BLOCK_SIZE];
	memcpy(expected, original, sizeof(expected));
	u32 allocated = 0, first_allocated = 0;
	for (; allocated < initial_free; allocated++) {
		u32 number;

		if (allocate(fs, &number) || number < first || number >= end)
			break;
		u32 bit = number - first;
		size_t byte = bit / 8;
		u8 mask = 1U << (bit % 8);
		if (expected[byte] & mask)
			break;
		expected[byte] |= mask;
		if (!allocated) {
			u8 buf[BLK_SECTOR_SIZE];

			first_allocated = number;
			check(counts_match(desc_sector, inode, initial_free - 1) &&
			      !blk_read(&disk.dev, bitmap_sector + byte / BLK_SECTOR_SIZE, 1, buf) &&
			      buf[byte % BLK_SECTOR_SIZE] == expected[byte],
			      inode ? "ext2: allocate an inode and decrement both counters" :
				      "ext2: allocate a block and decrement both counters");
		}
	}
	unsigned int writes = disk.writes;
	u32 unused = 0;
	bool exhausted = allocated == initial_free &&
			 allocate(fs, &unused) == -ENOSPC && !unused &&
			 counts_match(desc_sector, inode, 0) && disk.writes == writes;
	check(exhausted, inode ? "ext2: inode exhaustion returns ENOSPC" :
				 "ext2: block exhaustion returns ENOSPC");
	if (!exhausted)
		return;

	u32 released = 0;
	for (u32 nr = first; nr < end; nr++) {
		u32 bit = nr - first;

		if (original[bit / 8] & (1U << (bit % 8)))
			continue;
		if (release(fs, nr))
			break;
		released++;
	}
	check(released == allocated && matches_origin(),
	      inode ? "ext2: inode reclamation restores the bitmap and counts" :
		      "ext2: block reclamation restores the bitmap and counts");

	u32 reserved = inode ? fs->first_ino - 1 : disk_u32(desc + 8);
	writes = disk.writes;
	check(release(fs, first_allocated) == -EINVAL && release(fs, reserved) == -EINVAL &&
	      release(fs, end) == -EINVAL && disk.writes == writes,
	      "ext2: reject double frees, reserved entries and numbers beyond the group");
}

static void test_write_errors(struct ext2_fs *fs)
{
	for (unsigned int write = 1; write <= 3; write++) {
		u32 block = 0;

		disk.fail_at = disk.writes + write;
		check(ext2_alloc_block(fs, &block) == -EIO && !block && matches_origin() &&
		      !fs->write_failed,
		      "ext2: failed allocation restores every attempted metadata update");
	}

	u32 ino;
	int err = ext2_alloc_inode(fs, &ino);
	check(!err, "ext2: can allocate after a successful metadata rollback");
	if (!err) {
		disk.fail_at = disk.writes + 3;
		check(ext2_free_inode(fs, ino) == -EIO &&
		      !ext2_free_inode(fs, ino) && matches_origin(),
		      "ext2: failed reclamation restores the allocation for retry");
	}

	u32 block = 0;
	disk.fail_at = disk.writes + 3;
	disk.fail_rollback = true;
	err = ext2_alloc_block(fs, &block);
	unsigned int writes = disk.writes;
	check(err == -EIO && !block && fs->write_failed &&
	      ext2_alloc_block(fs, &block) == -EIO &&
	      ext2_write_bytes(fs, 0, "x", 1) == -EIO && disk.writes == writes,
	      "ext2: failed rollback stops further writes to the volume");
}

void test_ext2_alloc(void)
{
	struct ext2_fs fs = { .dev = &disk.dev };

	memset(&disk, 0, sizeof(disk));
	disk.dev.sectors = boot_disk->sectors;
	disk.dev.read_sector = read_sector;
	disk.dev.write_sector = write_sector;
	int err = ext2_read_super(&fs);
	check(!err && fs.writable && fs.block_size == TEST_BLOCK_SIZE,
	      "ext2 allocation: validate the boot image geometry on a private overlay");
	if (err || !fs.writable || fs.block_size != TEST_BLOCK_SIZE)
		return;
	test_capacity(&fs, false);
	test_capacity(&fs, true);
	test_write_errors(&fs);
}
