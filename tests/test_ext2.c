#include <minux/block.h>
#include <minux/buddy.h>
#include <minux/container_of.h>
#include <minux/errno.h>
#include <minux/ext2.h>
#include <minux/fcntl.h>
#include <minux/fs.h>
#include <minux/string.h>
#include "../fs/ext2_internal.h"
#include "test.h"

bool test_ext2_file_matches(const struct file *file, const u8 *expected, size_t size)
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

static const char pattern[] = "/disk/share/probe/pattern";

static bool check_pattern(struct file *f, size_t pos, size_t count, size_t expected)
{
	u8 buf[1100];

	memset(buf, 0xac, sizeof(buf));
	if (vfs_read_at(f, pos, buf, count) != (ssize_t)expected)
		return false;
	for (size_t i = 0; i < expected; i++)
		if (buf[i] != (u8)((pos + i) * 17 + (pos + i) / 1024))
			return false;
	return expected == sizeof(buf) || buf[expected] == 0xac;
}

/* 通过独立的扇区缓存读取测试盘，可在视图中修改元数据。 */
enum fault { NO_FAULT, BAD_MAGIC, UNKNOWN_FEATURE, BAD_DIRENT, SPARSE_SUPER };
static struct block_device overlay;
static enum fault fault;

static const u8 root_dot_entry[] = { 2, 0, 0, 0, 12, 0, 1, 2, '.' };

static int faulty_read(struct block_device *dev, u64 sector, void *dst)
{
	u8 *p = dst;
	(void)dev;
	int err = blk_read(boot_disk, sector, 1, p);
	if (err)
		return err;
	if (sector == 2 && fault == BAD_MAGIC)
		p[56] = 0;
	if (sector == 2 && fault == UNKNOWN_FEATURE)
		p[99] |= 0x80;
	if (sector == 2 && fault == SPARSE_SUPER)
		p[100] |= 1;
	/* 根目录首项是 inode 2 的 "."，使它的 rec_len 无法前进。 */
	if (fault == BAD_DIRENT && !memcmp(p, root_dot_entry, sizeof(root_dot_entry)))
		p[4] = 0;
	return 0;
}

static bool noop_actor(struct dir_context *ctx, const char *name, size_t len,
		       size_t next_pos, u64 ino, unsigned char type)
{
	(void)ctx;
	(void)name;
	(void)len;
	(void)next_pos;
	(void)ino;
	(void)type;
	return true;
}

struct ext2_ent {
	char name[32];
	u64 ino;
	unsigned char type;
};

struct ext2_collect {
	struct dir_context ctx;
	struct ext2_ent entries[40];
	size_t count;
	size_t stop_at;
};

static bool ext2_collect_actor(struct dir_context *ctx, const char *name, size_t len,
			       size_t next_pos, u64 ino, unsigned char type)
{
	struct ext2_collect *st = container_of(ctx, struct ext2_collect, ctx);

	(void)next_pos;
	if (st->count >= st->stop_at || st->count >= sizeof(st->entries) / sizeof(st->entries[0]) ||
	    len >= sizeof(st->entries[0].name))
		return false;
	memcpy(st->entries[st->count].name, name, len);
	st->entries[st->count].name[len] = '\0';
	st->entries[st->count].ino = ino;
	st->entries[st->count].type = type;
	st->count++;
	return true;
}

static void test_bad_metadata(void)
{
	for (fault = BAD_MAGIC; fault <= BAD_DIRENT; fault++) {
		struct inode *root = NULL, *bin;
		struct dir_context ctx = { .actor = noop_actor };
		u64 before = buddy_free_pages();
		memset(&overlay, 0, sizeof(overlay));
		overlay.read_sector = faulty_read;
		overlay.sectors = boot_disk->sectors;
		int err = ext2_mount(&overlay, &root);
		if (fault == BAD_DIRENT)
			check(!err && vfs_lookup(root, "/bin", &bin) == -EIO &&
			      root->iterate(root, &ctx) == -EIO,
			      "ext2: reject zero-length directory entry");
		else
			check(err == (fault == BAD_MAGIC ? -EINVAL : -ENOTSUP) && !root,
			      "ext2: reject incompatible superblock before publishing root");
		if (root)
			ext2_destroy(root);
		check(buddy_free_pages() == before, "ext2: reclaim private mount and cached inodes");
	}
}

static int reject_test_write(struct block_device *dev, u64 sector, const void *src)
{
	(void)dev;
	(void)sector;
	(void)src;
	return -EIO;
}

static void test_read_only_disk(bool device_read_only)
{
	static const char new_file[] = "/disk/bin/new";
	struct path saved_root = vfs_root;
	struct file reader = { 0 }, file = { 0 };

	memset(&overlay, 0, sizeof(overlay));
	overlay.sectors = boot_disk->sectors;
	overlay.read_sector = faulty_read;
	overlay.write_sector = reject_test_write;
	overlay.read_only = device_read_only;
	fault = device_read_only ? NO_FAULT : SPARSE_SUPER;

	int err = rootfs_init(&overlay);
	check(!err, device_read_only ? "ext2: mount /disk on a read-only device" :
				      "ext2: mount /disk with the read-only compatible sparse_super feature");
	if (err)
		return;
	struct vfsmount *mnt = vfs_root.mnt;

	err = vfs_open(root_inode, pattern, &reader);
	check(vfs_open_flags(root_inode, pattern, O_WRONLY, &file) == -EROFS,
	      "ext2: a read-only mount rejects a writable open");
	check(vfs_open_flags(root_inode, pattern, O_WRONLY | O_TRUNC, &file) == -EROFS,
	      "ext2: a read-only mount rejects truncation");
	check(vfs_open_flags(root_inode, new_file, O_CREAT | O_WRONLY, &file) == -EROFS &&
	      vfs_open(root_inode, new_file, &file) == -ENOENT &&
	      vfs_mkdir_path(&vfs_root, &vfs_root, "/disk/bin/ro-dir", 0755) == -EROFS &&
	      vfs_unlink_path(&vfs_root, &vfs_root, pattern, 0) == -EROFS &&
	      vfs_unlink_path(&vfs_root, &vfs_root, "/disk/bin", AT_REMOVEDIR) == -EROFS &&
	      vfs_rename_path(&vfs_root, pattern, &vfs_root, "/disk/share/probe/ro-mv",
			      &vfs_root, 0) == -EROFS,
	      "ext2: a read-only mount rejects create, mkdir, unlink, rmdir and rename");
	check(!err && reader.inode->size == 17 * 1024 + 37 &&
	      check_pattern(&reader, 12 * 1024 - 19, 1059, 1059),
	      "ext2: read the original file on the read-only mount");
	vfs_close(&reader);

	vfs_set_root(&saved_root);
	vfs_umount_tree(mnt);
}

#define WRITE_TEST_BLOCK_SIZE 1024U
#define WRITE_TEST_BLOCKS 4U
#define WRITE_TEST_VOLUME_SIZE (WRITE_TEST_BLOCKS * WRITE_TEST_BLOCK_SIZE)

static struct write_test_disk {
	struct block_device dev;
	unsigned int reads, writes;
	u8 data[WRITE_TEST_VOLUME_SIZE + BLK_SECTOR_SIZE];
} write_disk;

static int read_test_sector(struct block_device *dev, u64 sector, void *dst)
{
	struct write_test_disk *disk = container_of(dev, struct write_test_disk, dev);

	disk->reads++;
	memcpy(dst, disk->data + sector * BLK_SECTOR_SIZE, BLK_SECTOR_SIZE);
	return 0;
}

static int write_test_sector(struct block_device *dev, u64 sector, const void *src)
{
	struct write_test_disk *disk = container_of(dev, struct write_test_disk, dev);

	disk->writes++;
	memcpy(disk->data + sector * BLK_SECTOR_SIZE, src, BLK_SECTOR_SIZE);
	return 0;
}

static void test_byte_writes(void)
{
	struct block_device *dev = &write_disk.dev;
	struct ext2_fs fs = {
		.dev = dev,
		.blocks = WRITE_TEST_BLOCKS,
		.block_size = WRITE_TEST_BLOCK_SIZE,
	};
	const u64 volume_end = WRITE_TEST_VOLUME_SIZE;
	const u64 last_block = volume_end - WRITE_TEST_BLOCK_SIZE;
	const u64 first_sector = last_block / BLK_SECTOR_SIZE;
	const size_t patch_offset = BLK_SECTOR_SIZE - 2;
	const u8 patch[] = { 0x12, 0x34, 0x56, 0x78 };
	u8 expected[WRITE_TEST_BLOCK_SIZE], actual[WRITE_TEST_BLOCK_SIZE];

	memset(&write_disk, 0, sizeof(write_disk));
	dev->sectors = sizeof(write_disk.data) / BLK_SECTOR_SIZE;
	dev->read_sector = read_test_sector;
	dev->write_sector = write_test_sector;
	memset(write_disk.data + last_block, 0x3c, BLK_SECTOR_SIZE);
	memset(write_disk.data + last_block + BLK_SECTOR_SIZE, 0x52, BLK_SECTOR_SIZE);
	memset(write_disk.data + volume_end, 0xa5, BLK_SECTOR_SIZE);
	memcpy(expected, write_disk.data + last_block, sizeof(expected));
	memcpy(expected + patch_offset, patch, sizeof(patch));
	check(!blk_read_cached(dev, first_sector, 2, actual) &&
	      !ext2_write_bytes(&fs, last_block + patch_offset, patch, sizeof(patch)) &&
	      !blk_read_cached(dev, first_sector, 2, actual) &&
	      !memcmp(actual, expected, sizeof(expected)) &&
	      !memcmp(write_disk.data + last_block, expected, sizeof(expected)) &&
	      write_disk.reads == 2 && write_disk.writes == 2,
	      "ext2: unaligned cross-sector write updates cache and preserves surrounding bytes");

	check(!ext2_write_bytes(&fs, 0, expected, BLK_SECTOR_SIZE) &&
	      !memcmp(write_disk.data, expected, BLK_SECTOR_SIZE) &&
	      write_disk.reads == 2 && write_disk.writes == 3,
	      "ext2: full-sector write needs no preliminary read");

	expected[sizeof(expected) - 1] = patch[0];
	check(!ext2_write_bytes(&fs, volume_end - 1, patch, 1) &&
	      !ext2_write_bytes(&fs, volume_end, NULL, 0) &&
	      !memcmp(write_disk.data + last_block, expected, sizeof(expected)),
	      "ext2: write the last volume byte and accept a zero-length write at the end");

	unsigned int reads = write_disk.reads, writes = write_disk.writes;
	memset(actual, 0xa5, BLK_SECTOR_SIZE);
	check(ext2_write_bytes(&fs, volume_end - 1, patch + 1, 2) == -EINVAL &&
	      ext2_write_bytes(&fs, volume_end, patch, 1) == -EINVAL &&
	      ext2_write_bytes(&fs, ~0ULL, patch, sizeof(patch)) == -EINVAL &&
	      write_disk.reads == reads && write_disk.writes == writes &&
	      !memcmp(write_disk.data + last_block, expected, sizeof(expected)) &&
	      !memcmp(write_disk.data + volume_end, actual, BLK_SECTOR_SIZE),
	      "ext2: reject the entire out-of-volume write and protect the appended sector");

	dev->read_only = true;
	int err = ext2_write_bytes(&fs, BLK_SECTOR_SIZE + 1, patch, sizeof(patch));
	dev->read_only = false;
	dev->write_sector = NULL;
	check(err == -EROFS &&
	      ext2_write_bytes(&fs, BLK_SECTOR_SIZE + 1, patch, sizeof(patch)) == -EROFS &&
	      write_disk.reads == reads && write_disk.writes == writes,
	      "ext2: reject a non-writable device before reading a partial sector");
}

void test_ext2(void)
{
	struct inode *node;
	struct file f = { 0 };
	int err = vfs_open(root_inode, pattern, &f);

	check(!err && f.inode->size == 17 * 1024 + 37, "ext2: lookup nested regular file");
	if (err)
		return;
	check(check_pattern(&f, 1001, 1073, 1073), "ext2: unaligned read across three direct blocks");
	check(check_pattern(&f, 12 * 1024 - 19, 1059, 1059), "ext2: direct to single-indirect transition");
	check(check_pattern(&f, f.inode->size - 47, 100, 47) &&
	      check_pattern(&f, f.inode->size, 8, 0), "ext2: short tail read and EOF");
	check(vfs_write_at(&f, 0, "x", 1) == -EBADF, "ext2: reject writes through a read-only file handle");
	vfs_close(&f);
	check(!vfs_open_flags(root_inode, pattern, O_RDWR, &f), "ext2: allow a writable open on the boot mount");
	vfs_close(&f);
	check(!vfs_lookup(root_inode, "/disk/share/probe/../../..", &node) && node == root_inode &&
	      vfs_open(root_inode, "/disk/bin", &f) == -EISDIR &&
	      vfs_open(root_inode, "/disk/bin/child/sub", &f) == -ENOTDIR,
	      "ext2: directory semantics and .. across the mount");
	check(vfs_open(root_inode, "/bin/child", &f) == -ENOENT &&
	      !vfs_open(root_inode, "/disk/bin/child", &f), "ext2: executable exists only on disk");

	struct file disk_dir = { 0 }, bin_dir = { 0 };
	struct ext2_collect full = { .ctx = { .actor = ext2_collect_actor }, .stop_at = 8 };
	struct ext2_collect step = { .ctx = { .actor = ext2_collect_actor } };
	struct ext2_collect bin_list = { .ctx = { .actor = ext2_collect_actor }, .stop_at = 8 };
	size_t pos = 0;
	bool match = false;
	if (!vfs_open_path(&vfs_root, &vfs_root, "/disk", O_RDONLY | O_DIRECTORY, &disk_dir)) {
		if (!vfs_iterate(&disk_dir, &full.ctx)) {
			for (unsigned int guard = 0; guard < 16; guard++) {
				size_t prev = step.count;

				step.ctx.pos = pos;
				step.stop_at = prev + 1;
				if (vfs_iterate(&disk_dir, &step.ctx))
					break;
				pos = step.ctx.pos;
				if (step.count == prev)
					break;
			}
			match = full.count == step.count && full.count >= 4;
			for (size_t i = 0; match && i < full.count; i++)
				match = full.entries[i].ino == step.entries[i].ino &&
					full.entries[i].type == step.entries[i].type &&
					!strcmp(full.entries[i].name, step.entries[i].name);
		}
	}
	step.ctx.pos = pos;
	step.stop_at = step.count + 1;
	check(match && S_ISDIR(disk_dir.inode->mode) && disk_dir.inode->ino == 2 &&
	      !strcmp(full.entries[0].name, ".") && full.entries[0].ino == 2 &&
	      full.entries[0].type == DT_DIR &&
	      !strcmp(full.entries[1].name, "..") && full.entries[1].ino == 2 &&
	      full.entries[1].type == DT_DIR &&
	      !vfs_iterate(&disk_dir, &step.ctx) && step.count == full.count,
	      "ext2: batched directory iteration matches full listing and ends at EOF");
	check(!vfs_open_path(&vfs_root, &vfs_root, "/disk/bin", O_RDONLY | O_DIRECTORY, &bin_dir) &&
	      !vfs_iterate(&bin_dir, &bin_list.ctx) && bin_list.count == 3 &&
	      !strcmp(bin_list.entries[2].name, "child") &&
	      bin_list.entries[2].type == DT_REG &&
	      bin_list.entries[2].ino == f.inode->ino && S_ISREG(f.inode->mode),
	      "ext2: report directory and regular file ino and d_type");
	vfs_close(&disk_dir);
	vfs_close(&bin_dir);
	vfs_close(&f);

	struct file many_dir = { 0 };
	struct inode *first_many, *last_many;
	struct ext2_collect many_full = { .ctx = { .actor = ext2_collect_actor }, .stop_at = 40 };
	struct ext2_collect many_step = { .ctx = { .actor = ext2_collect_actor } };
	size_t many_pos = 0;
	bool many_ok = false;
	if (!vfs_open_path(&vfs_root, &vfs_root, "/disk/share/many", O_RDONLY | O_DIRECTORY, &many_dir) &&
	    !vfs_iterate(&many_dir, &many_full.ctx)) {
		for (unsigned int guard = 0; guard < 44; guard++) {
			size_t prev = many_step.count;

			many_step.ctx.pos = many_pos;
			many_step.stop_at = prev + 1;
			if (vfs_iterate(&many_dir, &many_step.ctx))
				break;
			many_pos = many_step.ctx.pos;
			if (many_step.count == prev)
				break;
		}
		many_ok = many_dir.inode->size >= 2048 &&
			  many_full.count == 38 && many_step.count == 38;
		for (size_t i = 0; many_ok && i < many_full.count; i++)
			many_ok = many_full.entries[i].ino == many_step.entries[i].ino &&
				  many_full.entries[i].type == many_step.entries[i].type &&
				  !strcmp(many_full.entries[i].name, many_step.entries[i].name);
	}
	check(many_ok &&
	      !vfs_lookup(root_inode, "/disk/share/many/entry-00-multi-block-dir", &first_many) &&
	      !vfs_lookup(root_inode, "/disk/share/many/entry-35-multi-block-dir", &last_many) &&
	      !strcmp(many_full.entries[2].name, "entry-00-multi-block-dir") &&
	      many_full.entries[2].ino == first_many->ino &&
	      !strcmp(many_full.entries[37].name, "entry-35-multi-block-dir") &&
	      many_full.entries[37].ino == last_many->ino,
	      "ext2: iterate and lookup across a multi-block directory");
	vfs_close(&many_dir);

	test_bad_metadata();
	test_read_only_disk(true);
	test_read_only_disk(false);
	test_byte_writes();
}
