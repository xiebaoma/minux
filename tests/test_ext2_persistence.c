#include <minux/block.h>
#include <minux/fcntl.h>
#include <minux/fs.h>
#include <minux/string.h>
#include "test.h"

#define DIRECT_BYTES (12 * 1024)
#define PATCH_OFFSET (DIRECT_BYTES - 3)

static const char kept_path[] = "/disk/share/probe/persist-kept";
static const char cut_path[] = "/disk/share/probe/persist-cut";
static const u8 patch[] = { 0xe1, 0x42, 0, 0x75, 0x16, 0xfc, 0xb9 };
static const u8 short_contents[] = { 's', 'h', 'o', 'r', 't', '\n' };
static u8 pattern[DIRECT_BYTES + 37];

static void fill_pattern(void)
{
	for (size_t i = 0; i < sizeof(pattern); i++)
		pattern[i] = (u8)(i * 17 + i / 1024);
}

static bool create_long_file(const char *path, struct file *file)
{
	return !vfs_open_flags(root_inode, path, O_CREAT | O_EXCL | O_RDWR, file) &&
	       vfs_write_at(file, 0, pattern, sizeof(pattern)) == sizeof(pattern) &&
	       test_ext2_file_matches(file, pattern, sizeof(pattern));
}

void test_ext2_persistence_write(void)
{
	struct file kept = { 0 }, cut = { 0 }, writer = { 0 };
	u8 byte;

	fill_pattern();
	bool ready = create_long_file(kept_path, &kept);
	check(ready, "create and read back persist-kept across the 12 KiB boundary");
	if (ready)
		check(vfs_write_at(&kept, PATCH_OFFSET, patch, sizeof(patch)) == sizeof(patch),
		      "overwrite existing bytes across the direct-to-indirect boundary");

	ready = create_long_file(cut_path, &cut);
	check(ready, "create and read back persist-cut across the 12 KiB boundary");
	if (!ready)
		goto out;
	ready = !vfs_open_flags(root_inode, cut_path, O_WRONLY | O_TRUNC, &writer) &&
		writer.inode == cut.inode && vfs_read_at(&cut, 0, &byte, 1) == 0;
	check(ready, "truncate persist-cut and observe EOF on the open handle");
	if (ready)
		check(vfs_write_at(&writer, 0, short_contents, sizeof(short_contents)) == sizeof(short_contents),
		      "write six bytes to the truncated file");
out:
	vfs_close(&writer);
	vfs_close(&cut);
	vfs_close(&kept);
}

void test_ext2_persistence_verify(void)
{
	struct file file = { 0 };

	fill_pattern();
	memcpy(pattern + PATCH_OFFSET, patch, sizeof(patch));
	check(boot_disk && boot_disk->read_only, "attach the same disk as a read-only device");
	check(!vfs_open(root_inode, kept_path, &file) &&
	      test_ext2_file_matches(&file, pattern, sizeof(pattern)),
	      "read persist-kept by name and match all 12325 bytes including the overwrite");
	vfs_close(&file);
	check(!vfs_open(root_inode, cut_path, &file) &&
	      test_ext2_file_matches(&file, short_contents, sizeof(short_contents)),
	      "read persist-cut by name and match exactly six bytes");
	vfs_close(&file);
}
