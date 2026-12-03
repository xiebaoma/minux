#include <minux/block.h>
#include <minux/byteorder.h>
#include <minux/errno.h>
#include <minux/ext2.h>
#include <minux/fcntl.h>
#include <minux/fs.h>
#include <minux/string.h>
#include "../fs/ext2_internal.h"
#include "test.h"

#define SUPER_SECTOR (1024 / BLK_SECTOR_SIZE)
#define TEST_BLOCK_SIZE 1024U
#define DIRECT_LIMIT (12 * TEST_BLOCK_SIZE)
#define FILE_LIMIT (DIRECT_LIMIT + TEST_BLOCK_SIZE / sizeof(u32) * TEST_BLOCK_SIZE)
#define INDIRECT_POINTER (40 + 12 * sizeof(u32))

struct copied_sector {
	u64 number;
	u8 data[BLK_SECTOR_SIZE];
};

/* 自测只在内存中保留改写过的扇区。 */
static struct {
	struct block_device dev;
	struct copied_sector sectors[40];
	unsigned int used, writes, fail_at;
	u64 fail_sector;
	bool fail_rollback, fail_sector_write;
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
	if (disk.fail_sector_write && disk.fail_sector == sector) {
		disk.fail_sector_write = false;
		return -EIO;
	}
	return disk.writes == disk.fail_at ? -EIO : 0;
}

static void reset_disk(void)
{
	memset(&disk, 0, sizeof(disk));
	disk.dev.sectors = boot_disk->sectors;
	disk.dev.read_sector = read_sector;
	disk.dev.write_sector = write_sector;
}

int test_rootfs_writable_disk(void)
{
	struct path saved_root = vfs_root, at;
	struct inode *root;

	reset_disk();
	int err = ext2_mount_writable(&disk.dev, &root);
	if (err)
		return err;
	err = rootfs_init(NULL);
	if (!err) {
		struct path private_root = vfs_root;

		err = path_walk(&private_root, &private_root, "/disk", 0, &at);
		if (!err)
			err = vfs_mount(&at, root, ext2_destroy);
		if (!err)
			return 0;
		vfs_set_root(&saved_root);
		vfs_umount_tree(private_root.mnt);
	}
	ext2_destroy(root);
	return err;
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

	reset_disk();
	int err = ext2_read_super(&fs);
	check(!err && fs.writable && fs.block_size == TEST_BLOCK_SIZE,
	      "ext2 allocation: validate the boot image geometry on a private overlay");
	if (err || !fs.writable || fs.block_size != TEST_BLOCK_SIZE)
		return;
	test_capacity(&fs, false);
	test_capacity(&fs, true);
	test_write_errors(&fs);
}

static const char child_path[] = "/bin/child";

static int mount_disk_copy(bool writable, struct path *path)
{
	struct inode *root;
	int err = writable ? ext2_mount_writable(&disk.dev, &root) : ext2_mount(&disk.dev, &root);

	if (err)
		return err;
	err = vfs_mount_root(root, ext2_destroy, path);
	if (err)
		ext2_destroy(root);
	return err;
}

static int read_disk_inode(const struct ext2_fs *fs, u32 ino, u8 raw[128], u64 *sector)
{
	u8 buf[BLK_SECTOR_SIZE];
	u64 desc_sector = (u64)(fs->first_block + 1) * TEST_BLOCK_SIZE / BLK_SECTOR_SIZE;
	int err = blk_read(fs->dev, desc_sector, 1, buf);

	if (err)
		return err;
	u64 pos = (u64)disk_u32(buf + 8) * TEST_BLOCK_SIZE + (u64)(ino - 1) * fs->inode_size;
	*sector = pos / BLK_SECTOR_SIZE;
	err = blk_read(fs->dev, *sector, 1, buf);
	if (!err)
		memcpy(raw, buf + pos % BLK_SECTOR_SIZE, 128);
	return err;
}

static bool file_matches(struct file *file, const u8 *expected, size_t size)
{
	u8 buf[BLK_SECTOR_SIZE];

	if (file->inode->size != size)
		return false;
	for (size_t pos = 0; pos < size; pos += sizeof(buf)) {
		size_t n = size - pos < sizeof(buf) ? size - pos : sizeof(buf);

		if (vfs_read_at(file, pos, buf, n) != (ssize_t)n || memcmp(buf, expected + pos, n))
			return false;
	}
	return vfs_read_at(file, size, buf, 1) == 0;
}

static void test_overwrite_and_extend(void)
{
	const u8 patch[] = { 0xf2, 0x9c, 0x5b, 0xd8 };
	const u8 append[] = { 0x36, 0xa7 };
	const u8 growth[] = { 0x5e, 0xa3, 0x67, 0xc2, 0x10, 0xbe };
	static u8 expected[DIRECT_LIMIT];
	struct ext2_fs fs = { .dev = &disk.dev };
	struct path path;
	struct file reader, writer;
	u8 raw[128];
	u64 sector;

	reset_disk();
	int err = mount_disk_copy(true, &path);
	check(!err, "ext2: open a private writable copy of the boot volume");
	if (err)
		return;
	bool opened = !vfs_open_path(&path, &path, child_path, O_RDWR, &writer) &&
		      !vfs_open_path(&path, &path, child_path, O_RDONLY, &reader) &&
		      !ext2_read_super(&fs) && !read_disk_inode(&fs, writer.inode->ino, raw, &sector);
	check(opened, "ext2: open the original regular file through the VFS");
	if (!opened)
		goto out;

	size_t size = reader.inode->size;
	size_t after_append = size + sizeof(append);
	size_t first_new_index = (after_append + TEST_BLOCK_SIZE - 1) / TEST_BLOCK_SIZE + 1;
	size_t growth_start = (first_new_index + 1) * TEST_BLOCK_SIZE - 2;
	size_t final_size = growth_start + sizeof(growth);
	u32 initial_sectors = disk_u32(raw + 28);
	bool ready = size >= TEST_BLOCK_SIZE && final_size <= sizeof(expected) &&
		     after_append % TEST_BLOCK_SIZE > sizeof(append) &&
		     disk_u32(raw + 40 + 4 * (after_append / TEST_BLOCK_SIZE));
	check(ready, "ext2: fixture fits the direct region with an allocated partial last block");
	if (!ready)
		goto out;
	memset(expected, 0, sizeof(expected));
	if (vfs_read_at(&reader, 0, expected, size) != (ssize_t)size) {
		check(false, "ext2: read the original contents before modifying the file");
		goto out;
	}

	size_t pos = BLK_SECTOR_SIZE - 2;
	memcpy(expected + pos, patch, sizeof(patch));
	check(vfs_write_at(&writer, pos, patch, sizeof(patch)) == sizeof(patch) &&
	      file_matches(&reader, expected, size),
	      "ext2: overwrite across sectors and preserve the remaining bytes and length");

	memcpy(expected + size, append, sizeof(append));
	check(vfs_write_at(&writer, size, append, sizeof(append)) == sizeof(append) &&
	      file_matches(&reader, expected, after_append) &&
	      !read_disk_inode(&fs, writer.inode->ino, raw, &sector) &&
	      disk_u32(raw + 28) == initial_sectors,
	      "ext2: extend inside an allocated block and preserve i_blocks");

	u32 tail = disk_u32(raw + 40 + 4 * (after_append / TEST_BLOCK_SIZE));
	check(tail && !ext2_write_bytes(&fs, (u64)tail * TEST_BLOCK_SIZE +
				       after_append % TEST_BLOCK_SIZE, "\xa5", 1),
	      "ext2: seed a stale byte just beyond EOF on the private copy");
	memcpy(expected + growth_start, growth, sizeof(growth));
	check(vfs_write_at(&writer, growth_start, growth, sizeof(growth)) == sizeof(growth) &&
	      file_matches(&reader, expected, final_size),
	      "ext2: allocate two direct blocks, zero bytes past the old EOF and keep the gap sparse");

	check(!read_disk_inode(&fs, writer.inode->ino, raw, &sector) &&
	      disk_u32(raw + 4) == final_size &&
	      disk_u32(raw + 28) == initial_sectors + 2 * TEST_BLOCK_SIZE / BLK_SECTOR_SIZE &&
	      !disk_u32(raw + 40 + 4 * (first_new_index - 1)) &&
	      disk_u32(raw + 40 + 4 * first_new_index) &&
	      disk_u32(raw + 40 + 4 * (first_new_index + 1)),
	      "ext2: persist the new length, direct pointers and sector count");

	unsigned int writes = disk.writes;
	check(vfs_write_at(&writer, FILE_LIMIT, "x", 1) == -EFBIG && disk.writes == writes,
	      "ext2: reject a write starting beyond the single-indirect region");
	vfs_umount_tree(path.mnt);
	memset(disk.dev.cache, 0, sizeof(disk.dev.cache));
	err = mount_disk_copy(false, &path);
	check(!err, "ext2: remount the modified copy with a cold cache");
	if (err)
		return;
	check(!vfs_open_path(&path, &path, child_path, O_RDONLY, &reader) &&
	      file_matches(&reader, expected, final_size),
	      "ext2: a fresh mount sees the exact modified contents and EOF");
out:
	vfs_umount_tree(path.mnt);
}

static void test_inode_write_failure(void)
{
	struct ext2_fs fs = { .dev = &disk.dev };
	struct path path;
	struct file file;
	u8 before[128], after[128], super[BLK_SECTOR_SIZE];
	u64 sector;

	reset_disk();
	int err = mount_disk_copy(true, &path);
	check(!err, "ext2: mount a private copy for an inode write failure");
	if (err)
		return;
	bool ready = !vfs_open_path(&path, &path, child_path, O_RDWR, &file) &&
		     !ext2_read_super(&fs) && !read_disk_inode(&fs, file.inode->ino, before, &sector) &&
		     !blk_read(&disk.dev, SUPER_SECTOR, 1, super);
	check(ready, "ext2: snapshot the original inode and block count");
	if (!ready)
		goto out;

	size_t size = file.inode->size;
	size_t pos = (size + TEST_BLOCK_SIZE - 1) / TEST_BLOCK_SIZE * TEST_BLOCK_SIZE;
	u64 desc_sector = (u64)(fs.first_block + 1) * TEST_BLOCK_SIZE / BLK_SECTOR_SIZE;
	disk.fail_sector = sector;
	disk.fail_sector_write = true;
	check(vfs_write_at(&file, pos, "x", 1) == -EIO && !disk.fail_sector_write &&
	      file.inode->size == size && !read_disk_inode(&fs, file.inode->ino, after, &sector) &&
	      !memcmp(before, after, sizeof(before)) && counts_match(desc_sector, false, disk_u32(super + 12)),
	      "ext2: a failed inode update restores the length and releases the new block");
	check(vfs_write_at(&file, pos, "x", 1) == 1 && file.inode->size == pos + 1,
	      "ext2: retry a write after rolling back the inode update");
out:
	vfs_umount_tree(path.mnt);
}

void test_ext2_write(void)
{
	test_overwrite_and_extend();
	test_inode_write_failure();
}

static int read_disk_block(struct block_device *dev, u32 block, u8 *buf)
{
	return blk_read(dev, (u64)block * (TEST_BLOCK_SIZE / BLK_SECTOR_SIZE),
			TEST_BLOCK_SIZE / BLK_SECTOR_SIZE, buf);
}

static void test_cross_indirect_boundary(void)
{
	static const char name[] = "/share/many/entry-00-multi-block-dir";
	static u8 expected[DIRECT_LIMIT + 37];
	struct ext2_fs fs = { .dev = &disk.dev };
	struct path path;
	struct file file;
	u8 before[128], raw[128], table[TEST_BLOCK_SIZE], super[BLK_SECTOR_SIZE];
	u64 inode_sector;

	reset_disk();
	int err = mount_disk_copy(true, &path);
	check(!err, "ext2: mount a private copy for the first indirect block");
	if (err)
		return;
	bool ready = !vfs_open_path(&path, &path, name, O_RDWR, &file) && !file.inode->size &&
		     !ext2_read_super(&fs) && !read_disk_inode(&fs, file.inode->ino, before, &inode_sector) &&
		     !disk_u32(before + INDIRECT_POINTER) && !blk_read(&disk.dev, SUPER_SECTOR, 1, super);
	check(ready, "ext2: start with an empty file without an indirect table");
	if (!ready)
		goto out;

	u64 desc_sector = (u64)(fs.first_block + 1) * TEST_BLOCK_SIZE / BLK_SECTOR_SIZE;
	u32 free_before = disk_u32(super + 12);
	for (size_t i = 0; i < sizeof(expected); i++)
		expected[i] = (u8)(i * 29 + i / TEST_BLOCK_SIZE + 65);

	disk.fail_sector = inode_sector;
	disk.fail_sector_write = true;
	check(vfs_write_at(&file, DIRECT_LIMIT, expected + DIRECT_LIMIT, 37) == -EIO &&
	      !disk.fail_sector_write && !file.inode->size &&
	      !read_disk_inode(&fs, file.inode->ino, raw, &inode_sector) &&
	      !memcmp(before, raw, sizeof(before)) && counts_match(desc_sector, false, free_before),
	      "ext2: a failed inode write releases the new indirect table and data block");

	check(vfs_write_at(&file, 0, expected, sizeof(expected)) == sizeof(expected) &&
	      file_matches(&file, expected, sizeof(expected)),
	      "ext2: write and read back 12 KiB plus 37 bytes across the direct boundary");
	bool stored = !read_disk_inode(&fs, file.inode->ino, raw, &inode_sector);
	check(stored && disk_u32(raw + 4) == sizeof(expected) &&
	      disk_u32(raw + 28) == 14 * TEST_BLOCK_SIZE / BLK_SECTOR_SIZE &&
	      counts_match(desc_sector, false, free_before - 14),
	      "ext2: count thirteen data blocks and one indirect table on disk");
	if (!stored)
		goto out;

	u32 indirect = disk_u32(raw + INDIRECT_POINTER);
	bool table_ok = indirect && !read_disk_block(&disk.dev, indirect, table) &&
			disk_u32(table) && disk_u32(table) != indirect;
	for (size_t i = sizeof(u32); table_ok && i < sizeof(table); i++)
		table_ok = !table[i];
	check(table_ok, "ext2: first indirect pointer is present and unused entries are zero");

	vfs_umount_tree(path.mnt);
	memset(disk.dev.cache, 0, sizeof(disk.dev.cache));
	err = mount_disk_copy(false, &path);
	check(!err, "ext2: remount the cross-boundary file with a cold cache");
	if (err)
		return;
	check(!vfs_open_path(&path, &path, name, O_RDONLY, &file) &&
	      file_matches(&file, expected, sizeof(expected)),
	      "ext2: a fresh mount reads all cross-boundary bytes and the exact EOF");
out:
	vfs_umount_tree(path.mnt);
}

static void test_extend_indirect_table(void)
{
	const u8 payload[] = { 0xa7, 0x65, 0x1a };
	const size_t entry = TEST_BLOCK_SIZE - sizeof(u32);
	struct ext2_fs fs = { .dev = &disk.dev };
	struct path path;
	struct file file;
	u8 before[128], raw[128], table[TEST_BLOCK_SIZE], updated[TEST_BLOCK_SIZE];
	u8 super[BLK_SECTOR_SIZE], buf[4];
	u64 inode_sector;

	reset_disk();
	int err = mount_disk_copy(true, &path);
	check(!err, "ext2: mount a private copy with an existing indirect table");
	if (err)
		return;
	bool ready = !vfs_open_path(&path, &path, "/share/probe/pattern", O_RDWR, &file) &&
		     !ext2_read_super(&fs) && !read_disk_inode(&fs, file.inode->ino, before, &inode_sector) &&
		     !blk_read(&disk.dev, SUPER_SECTOR, 1, super);
	u32 indirect = ready ? disk_u32(before + INDIRECT_POINTER) : 0;
	ready = ready && indirect && file.inode->size > DIRECT_LIMIT && file.inode->size < FILE_LIMIT - 2 &&
		!read_disk_block(&disk.dev, indirect, table) && !disk_u32(table + entry);
	check(ready, "ext2: the existing table has a free final entry");
	if (!ready)
		goto out;

	size_t offset = FILE_LIMIT - 2;
	size_t size = file.inode->size;
	u64 desc_sector = (u64)(fs.first_block + 1) * TEST_BLOCK_SIZE / BLK_SECTOR_SIZE;
	u32 free_before = disk_u32(super + 12);
	u64 failures[] = { ((u64)indirect * TEST_BLOCK_SIZE + entry) / BLK_SECTOR_SIZE, inode_sector };
	for (size_t i = 0; i < sizeof(failures) / sizeof(failures[0]); i++) {
		disk.fail_sector = failures[i];
		disk.fail_sector_write = true;
		check(vfs_write_at(&file, offset, payload, sizeof(payload)) == -EIO &&
		      !disk.fail_sector_write && file.inode->size == size &&
		      !read_disk_inode(&fs, file.inode->ino, raw, &inode_sector) &&
		      !memcmp(raw, before, sizeof(raw)) && !read_disk_block(&disk.dev, indirect, updated) &&
		      !memcmp(updated, table, sizeof(table)) && counts_match(desc_sector, false, free_before),
		      "ext2: a failed link in an existing table restores its entry and free counts");
	}

	check(vfs_write_at(&file, offset, payload, sizeof(payload)) == 2 &&
	      file.inode->size == FILE_LIMIT && vfs_read_at(&file, offset - 1, buf, sizeof(buf)) == 3 &&
	      !buf[0] && !memcmp(buf + 1, payload, 2) && vfs_read_at(&file, FILE_LIMIT, buf, 1) == 0,
	      "ext2: the final indirect entry grows the file and returns a short write at the limit");
	check(!read_disk_inode(&fs, file.inode->ino, raw, &inode_sector) &&
	      disk_u32(raw + INDIRECT_POINTER) == indirect &&
	      disk_u32(raw + 28) == disk_u32(before + 28) + TEST_BLOCK_SIZE / BLK_SECTOR_SIZE &&
	      counts_match(desc_sector, false, free_before - 1) &&
	      !read_disk_block(&disk.dev, indirect, updated) &&
	      !memcmp(updated, table, entry) && disk_u32(updated + entry) &&
	      disk_u32(updated + entry) != indirect,
	      "ext2: reusing the table preserves existing entries and charges one data block");
out:
	vfs_umount_tree(path.mnt);
}

void test_ext2_indirect_write(void)
{
	test_cross_indirect_boundary();
	test_extend_indirect_table();
}

/* 把最后一条有效目录项的余量变成独立的空槽。 */
static int seed_empty_dirent(struct ext2_fs *fs, u32 block, u8 data[TEST_BLOCK_SIZE], size_t *slot)
{
	if (read_disk_block(fs->dev, block, data))
		return -EIO;
	for (size_t off = 0; off + 8 <= TEST_BLOCK_SIZE;) {
		u8 *record = data + off;
		u16 rec = disk_u16(record + 4);
		size_t used = (8 + record[6] + 3) & ~3UL;

		if (rec < used || rec > TEST_BLOCK_SIZE - off)
			return -EIO;
		if (off + rec == TEST_BLOCK_SIZE && disk_u32(record) && rec - used >= 32) {
			u16 kept = cpu_to_le16(used), empty = cpu_to_le16(rec - used);

			memcpy(record + 4, &kept, sizeof(kept));
			memset(record + used, 0, rec - used);
			memcpy(record + used + 4, &empty, sizeof(empty));
			*slot = off + used;
			return ext2_write_bytes(fs, (u64)block * TEST_BLOCK_SIZE, data, TEST_BLOCK_SIZE);
		}
		off += rec;
	}
	return -EIO;
}

void test_ext2_create(void)
{
	static const char dirname[] = "/share/probe";
	static const char filename[] = "/share/probe/reused-slot";
	struct ext2_fs fs = { .dev = &disk.dev };
	struct path path;
	struct file dir, file;
	u8 raw[128], data[TEST_BLOCK_SIZE];
	u64 sector;

	reset_disk();
	int err = mount_disk_copy(true, &path);
	check(!err, "ext2: mount a private copy for directory insertion");
	if (err)
		return;
	bool ready = !vfs_open_path(&path, &path, dirname, O_RDONLY | O_DIRECTORY, &dir) &&
		     dir.inode->size == TEST_BLOCK_SIZE && !ext2_read_super(&fs) &&
		     !read_disk_inode(&fs, dir.inode->ino, raw, &sector);
	check(ready, "ext2: load the original one-block directory");
	if (!ready)
		goto out;
	u32 block = disk_u32(raw + 40);
	u32 dir_sectors = disk_u32(raw + 28);

	disk.fail_sector = (u64)block * TEST_BLOCK_SIZE / BLK_SECTOR_SIZE + 1;
	disk.fail_sector_write = true;
	check(vfs_open_path(&path, &path, filename, O_CREAT | O_EXCL | O_WRONLY, &file) == -EIO &&
	      !disk.fail_sector_write && matches_origin() &&
	      vfs_open_path(&path, &path, filename, O_RDONLY, &file) == -ENOENT,
	      "ext2: a failed directory write restores the inode and the original directory");

	size_t slot;
	err = seed_empty_dirent(&fs, block, data, &slot);
	check(!err, "ext2: seed an explicit unused directory slot");
	if (err)
		goto out;
	check(!vfs_open_path(&path, &path, filename, O_CREAT | O_EXCL | O_RDWR, &file) &&
	      dir.inode->size == TEST_BLOCK_SIZE && !file.inode->size &&
	      !read_disk_block(&disk.dev, block, data) && disk_u32(data + slot) == file.inode->ino &&
	      data[slot + 7] == 1 && !memcmp(data + slot + 8, "reused-slot", 11),
	      "ext2: reuse the unused slot with a regular-file directory entry");
	check(!vfs_open_path(&path, &path, filename, O_RDONLY, &file) &&
	      !read_disk_inode(&fs, file.inode->ino, raw, &sector) &&
	      disk_u16(raw) == 0100644 && disk_u16(raw + 26) == 1 &&
	      !disk_u32(raw + 4) && !disk_u32(raw + 28),
	      "ext2: initialize an empty regular inode with one directory link");

	char long_path[VFS_PATH_MAX] = "/share/probe/";
	size_t prefix = sizeof("/share/probe/") - 1;
	memset(long_path + prefix, 'n', sizeof(long_path) - prefix - 1);
	unsigned int created = 0;
	for (; created < 16 && dir.inode->size == TEST_BLOCK_SIZE; created++) {
		long_path[sizeof(long_path) - 2] = 'a' + created;
		err = vfs_open_path(&path, &path, long_path, O_CREAT | O_EXCL | O_WRONLY, &file);
		if (err)
			break;
	}
	check(!err && created > 1 && dir.inode->size == 2 * TEST_BLOCK_SIZE &&
	      !read_disk_inode(&fs, dir.inode->ino, raw, &sector) &&
	      disk_u32(raw + 4) == 2 * TEST_BLOCK_SIZE && disk_u32(raw + 44) &&
	      disk_u32(raw + 28) == dir_sectors + TEST_BLOCK_SIZE / BLK_SECTOR_SIZE,
	      "ext2: split live record slack and grow the directory by one block once full");

	vfs_umount_tree(path.mnt);
	memset(disk.dev.cache, 0, sizeof(disk.dev.cache));
	err = mount_disk_copy(true, &path);
	check(!err, "ext2: remount the expanded directory with a cold cache");
	if (err)
		return;
	check(vfs_open_path(&path, &path, long_path, O_CREAT | O_EXCL | O_WRONLY, &file) == -EEXIST &&
	      !vfs_open_path(&path, &path, long_path, O_RDONLY, &file) && !file.inode->size &&
	      !vfs_open_path(&path, &path, filename, O_RDONLY, &file) && !file.inode->size &&
	      !vfs_open_path(&path, &path, "/share/probe/pattern", O_RDONLY, &file),
	      "ext2: find new and original entries after remount and reject a duplicate");
out:
	vfs_umount_tree(path.mnt);
}

static int record_reclaimed_blocks(const struct ext2_fs *fs, const u8 *pointers,
				   size_t count, u8 *reclaimed)
{
	int blocks = 0;

	for (size_t i = 0; i < count; i++) {
		u32 block = disk_u32(pointers + i * sizeof(u32));
		if (!block)
			continue;
		if (block < fs->first_block || block >= fs->blocks)
			return -EIO;
		u32 bit = block - fs->first_block;
		reclaimed[bit / 8] |= 1U << (bit % 8);
		blocks++;
	}
	return blocks;
}

static bool can_reuse_reclaimed_blocks(struct ext2_fs *fs, const u8 *reclaimed,
				      u32 free_count, u32 released)
{
	u8 reserved[TEST_BLOCK_SIZE] = { 0 };
	u32 reused = 0;
	bool restored = true;

	for (u32 i = 0; i < free_count && reused < released; i++) {
		u32 block;

		if (ext2_alloc_block(fs, &block) || block < fs->first_block || block >= fs->blocks)
			break;
		u32 bit = block - fs->first_block;
		u8 mask = 1U << (bit % 8);
		if (reserved[bit / 8] & mask)
			break;
		reserved[bit / 8] |= mask;
		if (reclaimed[bit / 8] & mask)
			reused++;
	}
	for (u32 block = fs->first_block; block < fs->blocks; block++) {
		u32 bit = block - fs->first_block;
		if ((reserved[bit / 8] & (1U << (bit % 8))) && ext2_free_block(fs, block))
			restored = false;
	}
	return reused == released && restored;
}

static void test_truncate_file(const char *name, bool inject_errors)
{
	struct ext2_fs fs = { .dev = &disk.dev };
	struct path path;
	struct file reader, writer;
	u8 before[128], raw[128], meta[BLK_SECTOR_SIZE], head[8], buf[8];
	u8 expected[TEST_BLOCK_SIZE], actual[TEST_BLOCK_SIZE], reclaimed[TEST_BLOCK_SIZE] = { 0 };
	u64 inode_sector;

	reset_disk();
	int err = mount_disk_copy(true, &path);
	check(!err, "ext2: mount a private copy for O_TRUNC");
	if (err)
		return;
	bool ready = !vfs_open_path(&path, &path, name, O_RDONLY, &reader) &&
		     vfs_read_at(&reader, 0, head, sizeof(head)) == sizeof(head) &&
		     !ext2_read_super(&fs) && !read_disk_inode(&fs, reader.inode->ino, before, &inode_sector);
	check(ready, "ext2: keep an open reader and snapshot the original inode");
	if (!ready)
		goto out;

	u32 ino = reader.inode->ino;
	size_t old_size = reader.inode->size;
	u64 desc_sector = (u64)(fs.first_block + 1) * TEST_BLOCK_SIZE / BLK_SECTOR_SIZE;
	err = blk_read(&disk.dev, desc_sector, 1, meta);
	check(!err, "ext2: read the original block bitmap location and free counts");
	if (err)
		goto out;
	u32 bitmap = disk_u32(meta), free_blocks = disk_u16(meta + 12), free_inodes = disk_u16(meta + 14);
	u32 table = disk_u32(before + INDIRECT_POINTER);
	int released = record_reclaimed_blocks(&fs, before + 40, 13, reclaimed);
	if (table && released >= 0) {
		err = read_disk_block(&disk.dev, table, actual);
		int indirect = err ? err : record_reclaimed_blocks(&fs, actual, TEST_BLOCK_SIZE / sizeof(u32), reclaimed);

		released = indirect < 0 ? indirect : released + indirect;
	}
	ready = released > 0 && disk_u32(before + 28) == (u32)released * TEST_BLOCK_SIZE / BLK_SECTOR_SIZE &&
		!read_disk_block(&disk.dev, bitmap, expected);
	check(ready, "ext2: identify every original data block and the indirect table, if present");
	if (!ready)
		goto out;
	for (size_t i = 0; i < sizeof(expected); i++)
		expected[i] &= ~reclaimed[i];

	if (inject_errors) {
		const u64 fail_sectors[] = { inode_sector, desc_sector };

		for (size_t i = 0; i < sizeof(fail_sectors) / sizeof(fail_sectors[0]); i++) {
			disk.fail_sector = fail_sectors[i];
			disk.fail_sector_write = true;
			check(vfs_open_path(&path, &path, name, O_WRONLY | O_TRUNC, &writer) == -EIO &&
			      !disk.fail_sector_write && matches_origin() && reader.inode->size == old_size &&
			      vfs_read_at(&reader, 0, buf, sizeof(buf)) == sizeof(buf) &&
			      !memcmp(buf, head, sizeof(buf)),
			      "ext2: failed truncation restores the inode, bitmap and open reader");
		}
	}

	err = vfs_open_path(&path, &path, name, O_RDWR | O_TRUNC, &writer);
	check(!err && writer.inode == reader.inode && !reader.inode->size &&
	      vfs_read_at(&reader, 0, buf, sizeof(buf)) == 0,
	      "ext2: O_TRUNC keeps the same inode and makes an existing reader see EOF");
	if (err)
		goto out;

	const u8 zero_pointers[15 * sizeof(u32)] = { 0 };
	check(!read_disk_inode(&fs, ino, raw, &inode_sector) && !disk_u32(raw + 4) &&
	      !disk_u32(raw + 28) && !disk_u32(raw + 108) &&
	      !memcmp(raw + 40, zero_pointers, sizeof(zero_pointers)) &&
	      disk_u16(raw) == disk_u16(before) && disk_u16(raw + 26) == disk_u16(before + 26),
	      "ext2: the stored inode has zero length and pointers and keeps mode and links");
	free_blocks += released;
	check(!read_disk_block(&disk.dev, bitmap, actual) && !memcmp(expected, actual, sizeof(expected)) &&
	      counts_match(desc_sector, false, free_blocks) && counts_match(desc_sector, true, free_inodes),
	      "ext2: clear exactly the file's block bits and update both free-block counts");
	unsigned int writes = disk.writes;
	check(!vfs_open_path(&path, &path, name, O_WRONLY | O_TRUNC, &writer) && disk.writes == writes,
	      "ext2: repeat O_TRUNC on an empty file without additional writes");
	check(can_reuse_reclaimed_blocks(&fs, reclaimed, free_blocks, released) &&
	      counts_match(desc_sector, false, free_blocks),
	      "ext2: the allocator can reuse every reclaimed data and indirect block");

	vfs_umount_tree(path.mnt);
	memset(disk.dev.cache, 0, sizeof(disk.dev.cache));
	err = mount_disk_copy(false, &path);
	check(!err, "ext2: remount the truncated file with a cold cache");
	if (err)
		return;
	check(!vfs_open_path(&path, &path, name, O_RDONLY, &reader) &&
	      reader.inode->ino == ino && !reader.inode->size && vfs_read_at(&reader, 0, buf, sizeof(buf)) == 0,
	      "ext2: the original name and inode survive remount at EOF");
out:
	vfs_umount_tree(path.mnt);
}

void test_ext2_truncate(void)
{
	test_truncate_file(child_path, false);
	test_truncate_file("/share/probe/pattern", true);
}
