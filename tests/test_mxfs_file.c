#include <minux/block.h>
#include <minux/buddy.h>
#include <minux/errno.h>
#include <minux/irq.h>
#include <minux/limits.h>
#include <minux/mxfs.h>
#include <minux/slab.h>
#include <minux/string.h>
#include <minux/task.h>
#include <minux/fs.h>
#include <minux/fcntl.h>
#include "../fs/mxfs/internal.h"
#include "test.h"

#define B MXFS_BLOCK_SIZE
#define SECTORS MXFS_SECTORS_PER_BLOCK
#define BLOCKS 1152U
#define FIRST 21U
#define FILE_INO 2U
#define REG (MXFS_MODE_REG | 0644)
#define AT(n) ((u64)(n) * B)

static u8 data[3 * B], buf[3 * B];

/* 内存盘只从刚格式化的测试镜像读取初始元数据，故障注入绝不转发到真实驱动。 */
static struct {
	struct block_device dev;
	u8 *blocks[BLOCKS];
	unsigned int writes, flushes;
	u64 bad_read, bad_write;
	unsigned int bad_flush;
	u64 trace[8];
	bool pause, in_read, progressed;
} disk;

static int read_sector(struct block_device *dev, u64 sector, void *dst)
{
	(void)dev;
	if (disk.pause) {
		disk.pause = false;
		disk.in_read = true;
		schedule();
		disk.in_read = false;
	}
	if (sector == disk.bad_read)
		return -EIO;
	memcpy(dst, disk.blocks[sector / SECTORS] + sector % SECTORS * BLK_SECTOR_SIZE,
	       BLK_SECTOR_SIZE);
	return 0;
}

static int write_sector(struct block_device *dev, u64 sector, const void *src)
{
	(void)dev;
	disk.writes++;
	if (sector == disk.bad_write)
		return -EIO;
	if (disk.flushes < 8)
		disk.trace[disk.flushes] = sector / SECTORS;
	memcpy(disk.blocks[sector / SECTORS] + sector % SECTORS * BLK_SECTOR_SIZE,
	       src, BLK_SECTOR_SIZE);
	return 0;
}

static int flush(struct block_device *dev)
{
	(void)dev;
	return ++disk.flushes == disk.bad_flush ? -ETIMEDOUT : 0;
}

static void workers(void (*fn)(void *), void *arg, int n)
{
	unsigned long flags = arch_local_irq_save();
	int created = 0;

	while (created < n && task_create(fn, arg))
		created++;
	check(created == n, "spawn file test tasks");
	if (created)
		task_idle_once();
	arch_local_irq_restore(flags);
}

static struct mxfs *new_file(unsigned int available)
{
	struct mxfs *fs = NULL;
	u64 ino;

	disk.bad_read = disk.bad_write = ULLONG_MAX;
	disk.bad_flush = disk.flushes = disk.writes = 0;
	/* 仅前四块含有会变化的元数据，其余 inode 表块保持全零。 */
	for (unsigned int i = 0; i < 4; i++)
		if (mxfs_read_block(boot_disk, i, disk.blocks[i]))
			goto fail;
	for (unsigned int i = FIRST + available; i < BLOCKS; i++)
		disk.blocks[1][i / 8] |= 1U << (i % 8);
	if (!mxfs_init(&disk.dev, &fs) &&
	    !mxfs_inode_create(fs, REG, &ino, NULL) && ino == FILE_INO)
		return fs;
fail:
	check(false, "prepare memory-backed regular file");
	mxfs_destroy(fs);
	return NULL;
}

static bool free_is(struct mxfs *fs, u64 free)
{
	struct mxfs_space space;

	return !mxfs_get_space(fs, &space) && space.free_blocks == free;
}

static bool shape(struct mxfs *fs, u64 size, u64 blocks, u16 depth, u16 entries)
{
	struct mxfs_disk_inode inode = { 0 };

	return !mxfs_inode_read(fs, FILE_INO, &inode) && inode.size == size &&
	       inode.blocks == blocks && inode.extent_root.header.depth == depth &&
	       inode.extent_root.header.entries == entries;
}

static bool zeroes(const u8 *bytes, size_t len)
{
	for (size_t i = 0; i < len; i++)
		if (bytes[i])
			return false;
	return true;
}

static void basic_io(void)
{
	struct mxfs *fs = new_file(12);
	unsigned int writes = disk.writes;

	check(mxfs_file_read(fs, 2, 0, buf, 1) == 0 &&
	      !mxfs_file_write(fs, 2, ULLONG_MAX, NULL, 0) &&
	      !mxfs_file_read(fs, 2, 0, NULL, 0) && disk.writes == writes &&
	      shape(fs, 0, 0, 0, 0), "empty file and zero-length I/O");
	check(mxfs_file_read(fs, 0, 0, buf, 1) == -EINVAL &&
	      mxfs_file_read(fs, ULLONG_MAX, 0, buf, 1) == -EINVAL &&
	      mxfs_file_write(fs, 3, 0, data, 1) == -ENOENT &&
	      mxfs_file_write(fs, 2, 0, NULL, 1) == -EINVAL &&
	      mxfs_file_read(fs, 1, 0, buf, 1) == -EISDIR &&
	      mxfs_file_write(fs, 1, 0, data, 1) == -EISDIR &&
	      mxfs_file_read(fs, 2, 1, buf, SIZE_MAX) == -EOVERFLOW &&
	      mxfs_file_write(fs, 2, ULLONG_MAX, data, 2) == -EFBIG &&
	      mxfs_file_write(fs, 2, MXFS_MAX_FILE_SIZE - 1, data, 2) == -EFBIG &&
	      disk.writes == writes, "invalid arguments, directories and overflow never write");
	memset(data, 0x5a, sizeof(data));
	check(mxfs_file_write(fs, 2, 3, data, 2 * B + 7) == 2 * B + 7 &&
	      shape(fs, 2 * B + 10, 3, 0, 1) && free_is(fs, 9),
	      "unaligned three-block write merges sequential mappings");
	memset(buf, 0xdd, sizeof(buf));
	check(mxfs_file_read(fs, 2, 0, buf, sizeof(buf)) == 2 * B + 10 &&
	      zeroes(buf, 3) && !memcmp(buf + 3, data, 2 * B + 7) && buf[2 * B + 10] == 0xdd &&
	      !mxfs_file_read(fs, 2, ULLONG_MAX, buf, 1), "EOF clips reads without touching suffix");
	unsigned int before = disk.flushes;
	disk.bad_read = FIRST * SECTORS;
	memset(data, 0x39, 2 * B);
	check(mxfs_file_write(fs, 2, 0, data, 2 * B) == 2 * B &&
	      disk.flushes == before + 1 && free_is(fs, 9),
	      "whole-block overwrite skips data reads and shares one flush");
	disk.bad_read = ULLONG_MAX;
	check(mxfs_file_write(fs, 2, B - 1, "abc", 3) == 3 &&
	      mxfs_file_read(fs, 2, B - 2, buf, 5) == 5 && !memcmp(buf, "9abc9", 5) &&
	      shape(fs, 2 * B + 10, 3, 0, 1), "cross-block RMW preserves both neighbors");
	/* 模拟旧磁盘上 EOF 以外的非零尾部，分别验证块内和跨块跳写。 */
	memset(disk.blocks[FIRST + 2] + 10, 0xcc, B - 10);
	check(mxfs_file_write(fs, 2, 2 * B + 30, "x", 1) == 1 &&
	      mxfs_file_read(fs, 2, 2 * B + 10, buf, 21) == 21 && zeroes(buf, 20) && buf[20] == 'x',
	      "zero a newly exposed gap within an existing block");
	check(mxfs_file_write(fs, 2, 4 * B + 5, "y", 1) == 1 &&
	      mxfs_file_read(fs, 2, 2 * B + 31, buf, 2 * B) == 2 * B - 25 &&
	      zeroes(buf, 2 * B - 26) && buf[2 * B - 26] == 'y' && free_is(fs, 8),
	      "zero old EOF tail and read across holes without allocating");
	check(mxfs_file_write(fs, 2, MXFS_MAX_FILE_SIZE - 1, "z", 1) == 1 &&
	      shape(fs, MXFS_MAX_FILE_SIZE, 5, 0, 3) &&
	      mxfs_file_read(fs, 2, MXFS_MAX_FILE_SIZE - 2, buf, 3) == 2 &&
	      !buf[0] && buf[1] == 'z' && free_is(fs, 7), "last byte of maximum sparse file");
	mxfs_destroy(fs);
}

/* 用已有元数据接口预置右邻居，让 Next Fit 返回指定的中间块。 */
static void merge_cases(void)
{
	for (unsigned int left = 0; left <= 1; left++) {
		struct mxfs *fs = new_file(2 + left);
		struct mxfs_disk_inode inode = { 0 };
		u64 block;

		if (left)
			check(!mxfs_alloc_block(fs, &block), "reserve left neighbor");
		check(!mxfs_alloc_block(fs, &block) && !mxfs_alloc_block(fs, &block) &&
		      !mxfs_free_block(fs, block - 1) && !mxfs_inode_read(fs, 2, &inode),
		      "reserve right neighbor and leave middle block free");
		inode.size = 3 * B;
		inode.blocks = inode.extent_root.header.entries = 1 + left;
		if (left)
			inode.extent_root.extents[0] = (struct mxfs_extent){ 0, 1, FIRST };
		inode.extent_root.extents[left] = (struct mxfs_extent){ 2, 1, block };
		check(!mxfs_inode_write(fs, 2, &inode) && mxfs_file_write(fs, 2, B, "m", 1) == 1 &&
		      shape(fs, 3 * B, 2 + left, 0, 1), left ? "bridge both neighbors" : "merge right");
		mxfs_destroy(fs);
	}
	struct mxfs *fs = new_file(6);
	u64 other;

	check(mxfs_file_write(fs, 2, 0, "a", 1) == 1 && !mxfs_alloc_block(fs, &other) &&
	      mxfs_file_write(fs, 2, B, "b", 1) == 1 && shape(fs, B + 1, 2, 0, 2),
	      "logical adjacency alone cannot merge");
	mxfs_destroy(fs);
}

static bool sparse_run(struct mxfs *fs, unsigned int start, unsigned int end)
{
	for (unsigned int i = start; i < end; i++) {
		u8 byte = 1 + i % 251;

		if (mxfs_file_write(fs, 2, AT(2 * i), &byte, 1) != 1)
			return false;
	}
	return true;
}

static void tree_limits(void)
{
	struct mxfs *fs = new_file(1100);
	struct mxfs_disk_inode inode = { 0 };
	struct mxfs_extent_node *node = kmalloc(sizeof(*node));

	check(node && sparse_run(fs, 0, 7) && shape(fs, AT(12) + 1, 7, 0, 7) &&
	      sparse_run(fs, 7, 8) && shape(fs, AT(14) + 1, 9, 1, 1),
	      "upgrade seven inline records into one eight-record leaf");
	check(sparse_run(fs, 8, 255) && shape(fs, AT(508) + 1, 256, 1, 1),
	      "fill first external leaf");
	disk.flushes = 0;
	check(sparse_run(fs, 255, 256) && shape(fs, AT(510) + 1, 258, 1, 2) &&
	      !mxfs_inode_read(fs, 2, &inode), "split at record 256");
	if (node && inode.extent_root.header.entries == 2) {
		const struct mxfs_extent_index *idx = inode.extent_root.indexes;

		check(disk.flushes == 6 && disk.trace[0] == 1 && disk.trace[1] == 1 &&
		      disk.trace[2] == FIRST + 256 && disk.trace[3] == idx[1].child_block &&
		      disk.trace[4] == idx[0].child_block && disk.trace[5] == 3,
		      "flush allocation, data, new leaf, old leaf and inode in order");
		for (u16 i = 0; i < 2; i++) {
			mxfs_extent_node_decode(disk.blocks[idx[i].child_block], node);
			check(node->header.entries == 128 && idx[i].logical_start == 256U * i &&
			      node->extents[0].logical_start == idx[i].logical_start, "128+128 split");
		}
		u8 *leaf = disk.blocks[idx[1].child_block];
		leaf[MXFS_EXTENT_HEADER_SIZE] ^= 1;
		check(mxfs_file_read(fs, 2, 0, buf, 1) == -EINVAL &&
		      mxfs_file_write(fs, 2, 0, data, 1) == -EINVAL,
		      "reject mismatched index even outside requested range");
		leaf[MXFS_EXTENT_HEADER_SIZE] ^= 1;
		leaf = disk.blocks[idx[0].child_block];
		u8 *length = leaf + MXFS_EXTENT_HEADER_SIZE + 127 * MXFS_EXTENT_ENTRY_SIZE + MXFS_EX_LENGTH;
		*length = 3;
		check(mxfs_file_read(fs, 2, 0, buf, 1) == -EINVAL, "reject overlap across leaves");
		*length = 1;
	}
	kfree(node);
	check(sparse_run(fs, 256, 1023) && shape(fs, AT(2044) + 1, 1030, 1, 7),
	      "sequential fragmentation fills seven indexes");
	check(mxfs_file_write(fs, 2, AT(2045), "x", 1) == 1 && shape(fs, AT(2045) + 1, 1031, 1, 7),
	      "merge even when both root and target leaf are full");
	check(mxfs_file_write(fs, 2, AT(2048), "y", 1) == -EFBIG &&
	      shape(fs, AT(2045) + 1, 1031, 1, 7) && free_is(fs, 69) &&
	      mxfs_file_read(fs, 2, AT(2045), buf, 1) == 1 && *buf == 'x',
	      "full root refuses split without damaging tree or losing space");
	/* 上次回滚没有倒退 Next Fit 游标。第二块无法合并，第一块扩展必须保留。 */
	check(mxfs_file_write(fs, 2, AT(2046) - 1, "ab", 2) == 1 &&
	      shape(fs, AT(2046), 1031, 1, 7) && free_is(fs, 69) &&
	      mxfs_file_read(fs, 2, AT(2046) - 1, buf, 2) == 1 && buf[0] == 'a',
	      "short write when second chunk would require an eighth index");
	mutex_lock(&fs->lock);
	disk.flushes = 0;
	check(!mxfs_truncate_locked(fs, 2, false) && disk.flushes == 1032 &&
	      disk.trace[0] == 3 && disk.trace[1] == 1 && !mxfs_truncate_locked(fs, 2, false),
	      "detach sparse tree before freeing 1024 data blocks and seven leaves");
	mutex_unlock(&fs->lock);
	check(shape(fs, 0, 0, 0, 0) && free_is(fs, 1100), "truncate preserves empty inode");
	check(sparse_run(fs, 0, 256) && !mxfs_inode_read(fs, 2, &inode),
	      "prepare sparse two-leaf orphan");
	inode.nlink = 0;
	check(!mxfs_inode_write(fs, 2, &inode), "drop last link to sparse file");
	mutex_lock(&fs->lock);
	check(!mxfs_truncate_locked(fs, 2, true) &&
	      mxfs_truncate_locked(fs, 2, true) == -ENOENT &&
	      fs->maps[MXFS_RES_INODE].free == fs->layout.inode_count - 1 &&
	      zeroes(disk.blocks[3] + MXFS_INODE_SIZE, MXFS_INODE_SIZE),
	      "evict returns the inode slot exactly once");
	mutex_unlock(&fs->lock);
	check(free_is(fs, 1100), "evict frees sparse data and both leaves");
	mxfs_destroy(fs);
}

static void split_first_leaf(void)
{
	struct mxfs *fs = new_file(400);
	struct mxfs_disk_inode inode = { 0 };
	bool ok = true;

	/* 连续向树首插入，第二次分裂必须把已有的右叶及其索引一起后移。 */
	for (int i = 383; i >= 0 && ok; i--) {
		u8 value = i % 251 + 1;

		ok = mxfs_file_write(fs, 2, AT(2 * i), &value, 1) == 1;
	}
	check(ok && !mxfs_inode_read(fs, 2, &inode) && inode.blocks == 387 &&
	      inode.extent_root.header.entries == 3 &&
	      inode.extent_root.indexes[0].logical_start == 0 &&
	      inode.extent_root.indexes[1].logical_start == 256 &&
	      inode.extent_root.indexes[2].logical_start == 512,
	      "split leftmost leaf and shift later indexes");
	for (int i = 0; i < 384 && ok; i++)
		ok = mxfs_file_read(fs, 2, AT(2 * i), buf, 1) == 1 && buf[0] == i % 251 + 1;
	check(ok, "retain all mappings after reverse insertion");
	mxfs_destroy(fs);
}

static void corrupt_mappings(void)
{
	struct mxfs *fs = new_file(16);
	struct mxfs_disk_inode inode = { 0 };
	u8 *slot = disk.blocks[3] + MXFS_INODE_SIZE;

	check(sparse_run(fs, 0, 2) && !mxfs_inode_read(fs, 2, &inode), "prepare two extents");
	unsigned int writes = disk.writes;

	inode.extent_root.extents[1].physical_start = FIRST;
	mxfs_inode_encode(slot, &inode);
	check(mxfs_file_write(fs, 2, 0, data, 1) == -EINVAL, "reject aliased data blocks");
	inode.extent_root.extents[1].physical_start = FIRST + 2;
	mxfs_inode_encode(slot, &inode);
	check(mxfs_file_read(fs, 2, 0, buf, 1) == -EINVAL && disk.writes == writes,
	      "reject mappings to free blocks");
	inode.extent_root.extents[1].physical_start = FIRST + 1;
	mxfs_inode_encode(slot, &inode);
	check(sparse_run(fs, 2, 8) && !mxfs_inode_read(fs, 2, &inode), "prepare indexed inode");
	inode.blocks++;
	mxfs_inode_encode(slot, &inode);
	check(mxfs_file_read(fs, 2, B, buf, 1) == -EINVAL, "reject wrong external block count");
	inode.blocks--;
	mxfs_inode_encode(slot, &inode);
	u64 child = inode.extent_root.indexes[0].child_block;

	disk.blocks[child][MXFS_EXTENT_HEADER_SIZE + MXFS_EX_PHYSICAL] = child;
	check(mxfs_file_write(fs, 2, 0, data, 1) == -EINVAL, "reject data aliasing a leaf");
	mxfs_destroy(fs);
}

static void rollback(void)
{
	struct mxfs *fs = new_file(1);

	check(mxfs_file_write(fs, 2, 3, data, 2 * B) == B - 3 && shape(fs, B, 1, 0, 1) &&
	      free_is(fs, 0) && mxfs_file_write(fs, 2, B, data, 1) == -ENOSPC &&
	      mxfs_file_read(fs, 2, 3, buf, B) == B - 3 && !memcmp(data, buf, B - 3),
	      "ENOSPC returns only committed prefix and leaves file readable");
	mxfs_destroy(fs);
	for (unsigned int n = 7; n <= 255; n += 248) {
		unsigned int used = n == 7 ? 7 : 256;
		u64 size = AT((n - 1) * 2) + 1;

		fs = new_file(used + 1);
		check(sparse_run(fs, 0, n) && free_is(fs, 1), "one block left before tree growth");
		check(mxfs_file_write(fs, 2, AT(2 * n), data, 1) == -ENOSPC && free_is(fs, 1) &&
		      shape(fs, size, used, n != 7, n == 7 ? 7 : 1) &&
		      mxfs_file_read(fs, 2, size - 1, buf, 1) == 1 && buf[0] == 1 + (n - 1) % 251,
		      "return unlinked data block after upgrade or split runs out of space");
		mxfs_destroy(fs);
	}
	fs = new_file(10);
	check(sparse_run(fs, 0, 7), "prepare allocation failure at promotion");
	struct test_held_page *held = test_hold_all_but(1);
	ssize_t ret = mxfs_file_write(fs, 2, AT(14), data, 1);

	test_release_held(held);
	check(ret == -ENOMEM && free_is(fs, 3) && shape(fs, AT(12) + 1, 7, 0, 7),
	      "undo data allocation if leaf memory allocation fails");
	mxfs_destroy(fs);
}

static bool frozen(struct mxfs *fs)
{
	struct mxfs_space space;
	unsigned int writes = disk.writes;

	return mxfs_file_read(fs, 2, 0, buf, 1) == -EIO &&
	       mxfs_file_write(fs, 2, 0, data, 1) == -EIO &&
	       mxfs_get_space(fs, &space) == -EIO && disk.writes == writes;
}

static void faults(void)
{
	struct mxfs *fs = new_file(20);
	struct mxfs_disk_inode inode = { 0 };

	check(mxfs_file_write(fs, 2, 0, data, 2 * B) == 2 * B, "prepare data read errors");
	disk.bad_read = (FIRST + 1) * SECTORS + 3;
	memset(buf, 0xfe, sizeof(buf));
	check(mxfs_file_read(fs, 2, 0, buf, 2 * B) == B && !memcmp(buf, data, B) &&
	      buf[B] == 0xfe, "mid-sector error gives a clean short read");
	unsigned int flushes = disk.flushes;
	check(mxfs_file_write(fs, 2, 0, data, B + 1) == B &&
	      disk.flushes == flushes + 1 && free_is(fs, 18),
	      "flush overwrite prefix after subsequent RMW read fails");
	disk.bad_read = 3 * SECTORS;
	check(mxfs_file_write(fs, 2, AT(8), data, 1) == -EIO && free_is(fs, 18),
	      "inode read failure precedes any allocation");
	disk.bad_read = ULLONG_MAX;
	disk.bad_flush = disk.flushes + 1;
	check(mxfs_file_write(fs, 2, 0, data, 2 * B) == -ETIMEDOUT && frozen(fs),
	      "failed batch flush credits no pending bytes");
	mxfs_destroy(fs);

	fs = new_file(12);
	check(sparse_run(fs, 0, 8) && !mxfs_inode_read(fs, 2, &inode), "prepare external leaf error");
	u64 leaf = inode.extent_root.indexes[0].child_block;
	disk.bad_read = leaf * SECTORS + 2;
	check(mxfs_file_read(fs, 2, B, buf, 1) == -EIO &&
	      mxfs_file_write(fs, 2, B, data, 1) == -EIO && free_is(fs, 3),
	      "index read failure is not a hole and does not freeze");
	disk.bad_read = ULLONG_MAX;
	disk.bad_write = leaf * SECTORS + 2;
	check(mxfs_file_write(fs, 2, B, data, 1) == -EIO && frozen(fs) &&
	      (disk.blocks[1][(FIRST + 9) / 8] & (1U << ((FIRST + 9) % 8))),
	      "uncertain leaf write freezes without freeing a possibly referenced block");
	mxfs_destroy(fs);

	fs = new_file(5);
	disk.bad_write = 3 * SECTORS + 1;
	check(mxfs_file_write(fs, 2, 0, data, 1) == -EIO && frozen(fs),
	      "failed inode write cannot report successful extension");
	mxfs_destroy(fs);

	fs = new_file(5);
	disk.bad_flush = disk.flushes + 5;
	check(mxfs_file_write(fs, 2, 0, data, 2 * B) == B && frozen(fs),
	      "second data flush failure returns only the durable first block");
	mxfs_destroy(fs);

	fs = new_file(5);
	check(mxfs_file_write(fs, 2, 0, data, B) == B, "prepare partial data write");
	disk.bad_write = FIRST * SECTORS + 3;
	check(mxfs_file_write(fs, 2, 9, data, 1) == -EIO && frozen(fs),
	      "partial data sector write freezes instance");
	mxfs_destroy(fs);

	/* 升级外部叶子时的叶子块 Flush 失败：冻结实例，不得盲目释放可能已被引用的块。 */
	fs = new_file(12);
	check(sparse_run(fs, 0, 7), "prepare promotion leaf flush failure");
	disk.bad_flush = disk.flushes + 4;
	check(mxfs_file_write(fs, 2, AT(14), data, 1) == -ETIMEDOUT && frozen(fs) &&
	      (disk.blocks[1][(FIRST + 7) / 8] & (1U << ((FIRST + 7) % 8))) &&
	      (disk.blocks[1][(FIRST + 8) / 8] & (1U << ((FIRST + 8) % 8))),
	      "failed external leaf flush freezes without freeing blocks");
	mxfs_destroy(fs);

	/* mxfs_sync：正常刷盘、Flush 失败冻结、已冻结实例保持冻结且不再发 I/O。 */
	check(mxfs_sync(NULL) == -EINVAL, "reject NULL mxfs_sync");
	fs = new_file(4);
	unsigned int writes_before = disk.writes, flushes_before = disk.flushes;
	check(!mxfs_sync(fs) && disk.writes == writes_before &&
	      disk.flushes == flushes_before + 1,
	      "mxfs_sync flushes once without rewriting clean blocks");
	disk.bad_flush = disk.flushes + 1;
	check(mxfs_sync(fs) == -ETIMEDOUT && frozen(fs),
	      "mxfs_sync propagates flush error and freezes filesystem");
	disk.bad_flush = 0;
	flushes_before = disk.flushes;
	check(mxfs_sync(fs) == -EIO && disk.flushes == flushes_before && frozen(fs),
	      "mxfs_sync keeps frozen state and issues no further flush");
	mxfs_destroy(fs);
}

/* 独立字节数组作为参照，覆盖跳写、重复覆盖以及一次请求混合空洞和已有映射。 */
static void random_io(void)
{
	struct mxfs *fs = new_file(80);
	u8 *model = kzalloc(64 * B);
	u32 seed = 0x6655;
	size_t size = 0;
	bool ok = model != NULL;

	for (unsigned int i = 0; ok && i < 256; i++) {
		seed = seed * 1664525U + 1013904223U;
		size_t off = (seed >> 8) % (61 * B);
		size_t n = 1 + seed % sizeof(data);

		memset(data, i, n);
		ok = mxfs_file_write(fs, 2, off, data, n) == (ssize_t)n;
		memcpy(model + off, data, n);
		if (size < off + n)
			size = off + n;
		off = (seed >> 6) % size;
		n = size - off < sizeof(buf) ? size - off : sizeof(buf);
		ok = ok && mxfs_file_read(fs, 2, off, buf, sizeof(buf)) == (ssize_t)n &&
		     !memcmp(buf, model + off, n);
	}
	for (size_t off = 0; ok && off < size; off += sizeof(buf)) {
		size_t n = size - off < sizeof(buf) ? size - off : sizeof(buf);

		ok = mxfs_file_read(fs, 2, off, buf, sizeof(buf)) == (ssize_t)n &&
		     !memcmp(buf, model + off, n);
	}
	check(ok, "compare 256 deterministic random writes and reads with byte array");
	kfree(model);
	mxfs_destroy(fs);
}

/* 复用文件测试的内存盘；inode 2 已由 new_file 占用。 */
static void directory_cases(void)
{
	struct mxfs_entry e;
	struct mxfs *fs = new_file(2);
	u8 *first = disk.blocks[FIRST];
	char name[255];
	bool ok = true;

	if (!fs)
		return;
	mutex_lock(&fs->lock);
	check(mxfs_dir_open_locked(fs, 1, "a", 1, 0, &e) == -ENOENT &&
	      mxfs_dir_open_locked(fs, 1, "..", 2, REG, &e) == -EINVAL &&
	      mxfs_dir_open_locked(fs, 1, "a/b", 3, REG, &e) == -EINVAL,
	      "empty directory and invalid names");
	check(!mxfs_dir_open_locked(fs, 1, "a", 1, REG, &e) && e.created &&
	      e.ino == 3 && !e.inode.size && !e.inode.blocks && e.dir_size == B &&
	      mxfs_get_le16(first + 8) == 16 && mxfs_get_le16(first + 24) == B - 16 &&
	      !mxfs_dir_open_locked(fs, 1, "a", 1, REG, &e) && !e.created && e.ino == 3,
	      "first fit splits free record, shared table preserves new inode");
	unsigned int writes = disk.writes;
	static const u8 offsets[] = { 8, 8, 8, 9, 10, 11, 12, 12, 7, 24 };
	static const u8 values[] = { 0, 8, 17, 17, 5, 99, '/', '.', 1, 0 };

	for (size_t i = 0; i < sizeof(offsets); i++) {
		u8 old = first[offsets[i]];

		first[offsets[i]] = values[i];
		ok &= mxfs_dir_open_locked(fs, 1, "b", 1, REG, &e) == -EIO;
		first[offsets[i]] = old;
	}
	first[MXFS_DE_TYPE] = DT_DIR;
	ok &= mxfs_dir_open_locked(fs, 1, "a", 1, REG, &e) == -EIO;
	first[MXFS_DE_TYPE] = DT_REG;
	mxfs_put_le64(first, 4);
	ok &= mxfs_dir_open_locked(fs, 1, "a", 1, REG, &e) == -EIO;
	mxfs_put_le64(first, 3);
	check(ok && disk.writes == writes, "corrupt lengths, inode, name or type forbid creation");
	/* 16 + 14 * 272 + 264 = 4088，最后 8 字节必须并入记录。 */
	memset(name, 'x', sizeof(name));
	for (int i = 0; i < 15; i++) {
		name[0] = 'A' + i;
		ok &= !mxfs_dir_open_locked(fs, 1, name, i == 14 ? 252 : 255, REG, &e) && e.created;
	}
	check(ok && mxfs_get_le16(first + B - 272 + 8) == 272 &&
	      !mxfs_dir_open_locked(fs, 1, "last", 4, REG, &e) && e.dir_size == 2 * B &&
	      !mxfs_dir_open_locked(fs, 1, "last", 4, 0, &e) && e.ino == 19,
	      "absorb short tail and append a second directory block");
	/* 两种资源同时耗尽，删中间一项，复用时其余记录和目录大小不变。 */
	u64 spare;
	while (fs->maps[MXFS_RES_INODE].free && !mxfs_alloc_inode_locked(fs, &spare))
		;
	name[0] = 'B';
	u8 *mid = first + 16 + 272;
	memcpy(buf, first, B);
	check(!fs->maps[MXFS_RES_INODE].free && !fs->maps[MXFS_RES_BLOCK].free &&
	      !mxfs_dir_remove_locked(fs, 1, name, sizeof(name), 5, false) &&
	      !mxfs_truncate_locked(fs, 5, true) &&
	      zeroes(mid, 8) && mxfs_get_le16(mid + 8) == 272 && zeroes(mid + 10, 262) &&
	      !mxfs_dir_open_locked(fs, 1, "reuse", 5, REG, &e) && e.created && e.ino == 5 &&
	      e.dir_size == 2 * B && mxfs_get_le16(mid + 8) == 24 &&
	      mxfs_get_le16(mid + 24 + 8) == 248 && !memcmp(buf, first, 288) &&
	      !memcmp(buf + 560, first + 560, B - 560),
	      "reuse a middle record and the sole free inode on a completely full disk");
	u8 *root = disk.blocks[3];

	mxfs_put_le64(root + MXFS_INO_SIZE, B + 1);
	check(mxfs_dir_open_locked(fs, 1, "a", 1, 0, &e) == -EIO, "reject partial directory");
	mxfs_put_le64(root + MXFS_INO_SIZE, 3 * B);
	check(mxfs_dir_open_locked(fs, 1, "a", 1, 0, &e) == -EIO, "reject directory holes");
	mutex_unlock(&fs->lock);
	mxfs_destroy(fs);
}

/* 每个块正好 16 + 15 * 272 字节。人为隔开分配，迫使第八块升级外部索引。 */
static void fragmented_directory(void)
{
	struct mxfs *fs = new_file(15);
	struct mxfs_entry e;
	char name[255];
	bool ok = true;
	u64 spacer;

	if (!fs)
		return;
	mutex_lock(&fs->lock);
	for (int i = 0; i < 7; i++) {
		char short_name = 'a' + i;

		ok &= !mxfs_dir_open_locked(fs, 1, &short_name, 1, REG, &e) && e.created;
		memset(name, short_name, sizeof(name));
		for (int j = 0; j < 15; j++) {
			name[1] = 'A' + j;
			ok &= !mxfs_dir_open_locked(fs, 1, name, sizeof(name), REG, &e) && e.created;
		}
		ok &= !mxfs_alloc_block_locked(fs, &spacer);
	}
	u64 free = fs->maps[MXFS_RES_INODE].free;
	check(ok && e.dir_size == 7 * B && fs->maps[MXFS_RES_BLOCK].free == 1 &&
	      mxfs_dir_open_locked(fs, 1, "H", 1, REG, &e) == -ENOSPC &&
	      fs->maps[MXFS_RES_INODE].free == free && fs->maps[MXFS_RES_BLOCK].free == 1 &&
	      mxfs_dir_open_locked(fs, 1, "H", 1, 0, &e) == -ENOENT && !fs->failed,
	      "full directory promotion rolls back both data block and child inode");
	/* 释放第一个间隔块，尾部仍不连续。 */
	check(!mxfs_free_block_locked(fs, FIRST + 1) &&
	      !mxfs_dir_open_locked(fs, 1, "H", 1, REG, &e) && e.dir_size == 8 * B &&
	      !mxfs_dir_open_locked(fs, 1, "H", 1, 0, &e) &&
	      !mxfs_dir_open_locked(fs, 1, "a", 1, 0, &e) &&
	      fs->maps[MXFS_RES_BLOCK].free == 0,
	      "directory grows an external leaf and reloads old and new entries");
	mutex_unlock(&fs->lock);
	mxfs_destroy(fs);
}

static void directory_faults(void)
{
	struct mxfs_entry e;

	for (int i = 0; i < 8; i++) {
		struct mxfs *fs = new_file(i && i != 6 ? 1 : 0);

		if (!fs)
			return;
		mutex_lock(&fs->lock);
		u64 free = fs->maps[MXFS_RES_INODE].free;

		if (i == 1)
			disk.bad_read = 3 * SECTORS;
		if (i == 2) {
			check(!mxfs_dir_open_locked(fs, 1, "old", 3, REG, &e), "prime directory");
			disk.bad_write = FIRST * SECTORS + 1;
		}
		if (i == 3)
			disk.bad_flush = disk.flushes + 4;
		if (i == 4)
			fs->maps[MXFS_RES_INODE].free = 0;
		if (i == 5)
			disk.bad_flush = disk.flushes + 5; /* 父 inode */
		if (i == 6)
			disk.bad_flush = disk.flushes + 3; /* 回滚清零子 inode */
		struct test_held_page *held = i == 7 ? test_hold_all_but(2) : NULL;
		unsigned int before = disk.writes;
		int err = mxfs_dir_open_locked(fs, 1, "new", 3, REG, &e);

		if (i == 7)
			test_release_held(held);

		if (i == 0 || i == 1)
			check(err == (i ? -EIO : -ENOSPC) && !fs->failed &&
			      fs->maps[MXFS_RES_INODE].free == free &&
			      zeroes(disk.blocks[3] + 2 * MXFS_INODE_SIZE, MXFS_INODE_SIZE),
			      "directory read failure or ENOSPC preserves inode bitmap and table");
		else if (i == 7)
			check(err == -ENOMEM && !fs->failed && disk.writes == before,
			      "allocate directory and rollback buffers before writing");
		else if (i == 4)
			check(err == -ENOSPC && !fs->failed, "directory inode exhaustion");
		else {
			unsigned int writes = disk.writes;

			check(err < 0 && fs->failed &&
			      mxfs_dir_open_locked(fs, 1, "new", 3, REG, &e) == -EIO &&
			      writes == disk.writes, "uncertain directory write freezes without rollback");
		}
		mutex_unlock(&fs->lock);
		mxfs_destroy(fs);
	}

	/* 目录数据块读取失败：传播 -EIO 且不冻结实例，恢复后仍可正常查找与枚举。 */
	struct mxfs *fs = new_file(4);
	if (!fs)
		return;
	mutex_lock(&fs->lock);
	check(!mxfs_dir_open_locked(fs, 1, "item", 4, REG, &e) && e.created,
	      "create directory entry for directory block read error test");
	struct dir_context ctx = { .pos = 2 };
	disk.bad_read = FIRST * SECTORS + 3;
	check(mxfs_dir_open_locked(fs, 1, "item", 4, 0, &e) == -EIO &&
	      mxfs_dir_open_locked(fs, 1, "other", 5, REG, &e) == -EIO &&
	      mxfs_dir_iterate_locked(fs, 1, 1, &ctx) == -EIO &&
	      mxfs_dir_remove_locked(fs, 1, "item", 4, 3, false) == -EIO &&
	      !fs->failed,
	      "directory data block read errors propagate without freezing");
	disk.bad_read = ULLONG_MAX;
	check(!mxfs_dir_open_locked(fs, 1, "item", 4, 0, &e) && e.ino == 3,
	      "directory remains usable after transient data block read failure");
	mutex_unlock(&fs->lock);
	mxfs_destroy(fs);
}

static void reclaim_faults(void)
{
	for (unsigned int step = 1; step <= 3; step++) {
		struct mxfs *fs = new_file(2);
		struct mxfs_entry entry;

		mutex_lock(&fs->lock);
		check(!mxfs_dir_open_locked(fs, 1, "d", 1, MXFS_MODE_DIR | 0750, &entry),
		      "prepare shared parent and child inode block");
		disk.flushes = 0;
		disk.bad_flush = step;
		check(mxfs_dir_remove_locked(fs, 1, "d", 1, entry.ino, true) == -ETIMEDOUT &&
		      fs->failed && disk.flushes == step && disk.trace[0] == FIRST &&
		      (step < 2 || disk.trace[1] == 3) && (step < 3 || disk.trace[2] == 3) &&
		      mxfs_truncate_locked(fs, entry.ino, true) == -EIO && disk.flushes == step,
		      "failed directory, victim or parent flush stops deletion immediately");
		mutex_unlock(&fs->lock);
		mxfs_destroy(fs);
	}
	struct mxfs *fs = new_file(2);
	check(mxfs_file_write(fs, 2, 0, data, B + 1) == B + 1, "prime full disk for truncate");
	mutex_lock(&fs->lock);
	disk.flushes = 0;
	disk.bad_read = 3 * SECTORS;
	check(mxfs_truncate_locked(fs, 2, false) == -EIO && !fs->failed && !disk.flushes,
	      "inode read failure leaves original file intact");
	disk.bad_read = ULLONG_MAX;
	disk.bad_flush = 2;
	check(mxfs_truncate_locked(fs, 2, false) == -ETIMEDOUT && fs->failed &&
	      disk.flushes == 2 && !fs->maps[MXFS_RES_BLOCK].free &&
	      !mxfs_get_le64(disk.blocks[3] + MXFS_INODE_SIZE + MXFS_INO_SIZE),
	      "bitmap failure after detach freezes without crediting uncertain space");
	mutex_unlock(&fs->lock);
	mxfs_destroy(fs);
}

static void serial(void *arg)
{
	(void)arg;
	basic_io();
	random_io();
	merge_cases();
	tree_limits();
	split_first_leaf();
	corrupt_mappings();
	rollback();
	faults();
	directory_cases();
	fragmented_directory();
	directory_faults();
	reclaim_faults();
}

struct concurrent {
	struct mxfs *fs;
	unsigned int next;
	bool failed;
};

static void update_region(void *arg)
{
	struct concurrent *ctx = arg;
	unsigned long flags = arch_local_irq_save();
	unsigned int id = ctx->next++;
	u8 src[37], dst[37];

	arch_local_irq_restore(flags);
	for (unsigned int i = 1; i <= 40; i++) {
		u64 off = B - 50 + id * sizeof(src);

		memset(src, id * 50 + i, sizeof(src));
		if (mxfs_file_write(ctx->fs, 2, off, src, sizeof(src)) != sizeof(src))
			ctx->failed = true;
		schedule();
		if (mxfs_file_read(ctx->fs, 2, off, dst, sizeof(dst)) != sizeof(dst) ||
		    memcmp(src, dst, sizeof(src)))
			ctx->failed = true;
	}
}

static void prepare_workers(void *arg)
{
	struct concurrent *ctx = arg;

	ctx->fs = new_file(8);
}

struct mount_test {
	struct path mountpoint, root;
	struct inode *seen[4], *cold[4];
	unsigned int next, wins;
	bool ok;
};

static void mount_memory(void *arg)
{
	struct mount_test *test = arg;
	struct mxfs *fs = new_file(12), *duplicate;

	if (!fs)
		return;
	struct mxfs_entry entry;

	mutex_lock(&fs->lock);
	check(!mxfs_dir_open_locked(fs, 1, "cold", 4, REG, &entry) && entry.created,
	      "prepare uncached name before mount");
	mutex_unlock(&fs->lock);
	mxfs_destroy(fs);
	check(mxfs_mount(&disk.dev, NULL) == -EINVAL && !disk.dev.claimed,
	      "failed mount releases private instance");
	int err = mxfs_mount(&disk.dev, &test->mountpoint);

	check(!err && mxfs_init(&disk.dev, &duplicate) == -EBUSY && !duplicate,
	      "only one writable instance per device");
	test->ok = !err && !path_walk(&vfs_root, &vfs_root, "/disk", 0, &test->root) &&
		   test->root.mnt != vfs_root.mnt;
}

static void race_lookup(void *arg)
{
	struct mount_test *test = arg;
	unsigned int i = __atomic_fetch_add(&test->next, 1, __ATOMIC_RELAXED);

	if (vfs_lookup(root_inode, "/disk/cold", &test->cold[i]))
		test->ok = false;
}

static void race_open(void *arg)
{
	struct mount_test *test = arg;
	unsigned int i = __atomic_fetch_add(&test->next, 1, __ATOMIC_RELAXED);
	struct file file;
	struct inode *node;
	char name[] = "/disk/task0";

	if (disk.in_read && !vfs_lookup(root_inode, "/tmp", &node) &&
	    !vfs_lookup(root_inode, "/proc/uptime", &node))
		disk.progressed = true;
	int err = vfs_open_flags(root_inode, "/disk/common", O_RDWR | O_CREAT | O_EXCL, &file);

	if (!err) {
		__atomic_add_fetch(&test->wins, 1, __ATOMIC_RELAXED);
		vfs_close(&file);
	} else if (err != -EEXIST) {
		test->ok = false;
		return;
	}
	if (vfs_lookup(root_inode, "/disk/common", &test->seen[i]))
		test->ok = false;
	name[sizeof(name) - 2] += i;
	if (vfs_open_flags(root_inode, name, O_CREAT | O_WRONLY | O_TRUNC, &file)) {
		test->ok = false;
		return;
	}
	if (vfs_write_at(&file, B - 1, "ab", 2) != 2 || vfs_inode_size(file.inode) != B + 1)
		test->ok = false;
	vfs_close(&file);
}

static bool stop_after_dots(struct dir_context *ctx, const char *name, size_t len,
			    size_t next, u64 ino, unsigned char type)
{
	(void)name;
	(void)len;
	(void)next;
	(void)ino;
	return ctx->pos < 2 && type == DT_DIR;
}

static void verify_mount(void *arg)
{
	struct mount_test *test = arg;
	struct file a, b, dir;
	struct minux_stat st;
	char bytes[2];

	check(test->cold[0] && test->cold[0] == test->cold[1] &&
	      test->cold[0] == test->cold[2] && test->cold[0] == test->cold[3],
	      "concurrent cold lookups publish exactly one inode");
	check(test->ok && test->wins == 1 && test->next == 4 && test->seen[0] &&
	      test->seen[0] == test->seen[1] && test->seen[0] == test->seen[2] &&
	      test->seen[0] == test->seen[3], "concurrent exclusive create publishes exactly one inode");
	check(disk.progressed, "ramfs and procfs progress during a paused MXFS device request");
	int x = vfs_open_flags(root_inode, "/disk/task0", O_RDWR, &a);
	int y = vfs_open(root_inode, "/disk/task0", &b);

	check(!x && !y && a.inode == b.inode && a.path.dentry == b.path.dentry &&
	      vfs_write_at(&a, B, "z", 1) == 1 && vfs_read_at(&b, B - 1, bytes, 2) == 2 &&
	      !memcmp(bytes, "az", 2) && !vfs_stat_file(&b, &st) && st.st_size == B + 1,
	      "open files share dentry, size and data");
	if (!x)
		vfs_close(&a);
	if (!y)
		vfs_close(&b);
	check(vfs_rename_path(&vfs_root, "/disk/task0", &vfs_root, "/disk/new", &vfs_root, 0) ==
	      -EROFS, "disk rename remains unsupported");
	/* 12 个可用块中，目录占 1 块，4 个 task 文件各占 2 块。 */
	x = vfs_open_flags(root_inode, "/disk/common", O_RDWR, &a);
	check(!x && vfs_write_at(&a, 1, data, sizeof(data)) == 3 * B - 1 &&
	      !vfs_stat_file(&a, &st) && st.st_size == 3 * B &&
	      vfs_write_at(&a, 3 * B, data, 1) == -ENOSPC && vfs_inode_size(a.inode) == 3 * B,
	      "ENOSPC publishes only the committed prefix to VFS");
	if (!x)
		vfs_close(&a);
	x = vfs_open_flags(root_inode, "/disk/task1", O_WRONLY | O_TRUNC, &a);
	check(!x && vfs_write_at(&a, 0, data, 2 * B) == 2 * B &&
	      !vfs_unlink_path(&vfs_root, &vfs_root, "/disk/task0", 0),
	      "truncate and unlink each work without free blocks");
	if (!x)
		vfs_close(&a);
	bool ok = !vfs_unlink_path(&vfs_root, &vfs_root, "/disk/task1", 0) &&
		  !vfs_mkdir_path(&vfs_root, &vfs_root, "/disk/sub", 0755);
	size_t baseline = slab_allocated_objects();

	for (int i = 0; ok && i < 1000; i++) {
		const char *name = "/disk/sub/file";

		ok = !vfs_open_flags(root_inode, name, O_CREAT | O_EXCL | O_WRONLY, &a);
		if (!ok)
			break;
		ok = vfs_write_at(&a, B - 1, "ok", 2) == 2 &&
		     !vfs_unlink_path(&vfs_root, &vfs_root, name, 0) &&
		     !vfs_stat_file(&a, &st) && !st.st_nlink;
		vfs_close(&a);
	}
	check(ok && slab_allocated_objects() == baseline &&
	      !vfs_unlink_path(&vfs_root, &vfs_root, "/disk/sub", AT_REMOVEDIR),
	      "1000 unlinked files reuse slots, inode numbers and blocks without leaking nodes");
	struct dir_context ctx = { .actor = stop_after_dots };
	int err = vfs_open_path(&vfs_root, &vfs_root, "/disk", O_DIRECTORY, &dir);

	check(!err && !vfs_iterate(&dir, &ctx) && ctx.pos == 2 && dir.inode->size == B,
	      "actor refusal leaves first real entry pending");
	if (!err) {
		ctx.pos = 3;
		check(vfs_iterate(&dir, &ctx) == -EINVAL, "reject non-boundary directory cookie");
		vfs_close(&dir);
	}
}

/* 第一个任务在读盘期间让出 CPU，第二个必须等到同一实例完成发布。 */
static void race_replace(void *arg)
{
	struct mount_test *test = arg;
	const char *name = "/disk/task2";
	struct file file;

	if (!__atomic_fetch_add(&test->next, 1, __ATOMIC_RELAXED)) {
		if (vfs_open_flags(root_inode, name, O_RDWR, &file)) {
			test->ok = false;
			return;
		}
		disk.pause = true;
		if (vfs_unlink_path(&vfs_root, &vfs_root, name, 0))
			test->ok = false;
		schedule();
		if (file.inode->nlink || vfs_write_at(&file, 0, "old", 3) != 3)
			test->ok = false;
	} else {
		if (!disk.in_read || vfs_open_flags(root_inode, name, O_CREAT | O_EXCL | O_RDWR, &file)) {
			test->ok = false;
			return;
		}
		if (vfs_write_at(&file, 0, "new", 3) != 3)
			test->ok = false;
	}
	vfs_close(&file);
}

static void race_truncate(void *arg)
{
	struct mount_test *test = arg;
	struct file file;
	size_t pos = 0;

	if (!__atomic_fetch_add(&test->next, 1, __ATOMIC_RELAXED)) {
		if (vfs_open(root_inode, "/disk/task2", &file)) {
			test->ok = false;
			return;
		}
		if (vfs_read_at(&file, 0, buf, 3) != 3 || memcmp(buf, "new", 3))
			test->ok = false;
		vfs_close(&file);
		disk.pause = true;
		if (vfs_open_flags(root_inode, "/disk/task2", O_WRONLY | O_TRUNC, &file)) {
			test->ok = false;
			return;
		}
	} else {
		if (!disk.in_read || vfs_open_flags(root_inode, "/disk/task2", O_RDWR | O_APPEND, &file)) {
			test->ok = false;
			return;
		}
		if (vfs_file_write(&file, &pos, "a", 1) != 1 || pos != 1)
			test->ok = false;
	}
	vfs_close(&file);
}

static void failed_reclaim(void *arg)
{
	(void)arg;
	struct file file;
	struct inode *node;

	disk.bad_flush = disk.flushes + 3; /* 目录项、nlink、空树 */
	check(vfs_unlink_path(&vfs_root, &vfs_root, "/disk/task2", 0) == -EIO &&
	      vfs_lookup(root_inode, "/disk/common", &node) == -EIO &&
	      vfs_open(root_inode, "/disk/task3", &file) == -EIO &&
	      disk.flushes == disk.bad_flush, "frozen mount rejects warm cache hits after failed evict");
}

/* 第二块最小 5 块内存盘，用于验证 vfs_sync_all 跨多挂载点同步与错误保留。 */
static struct {
	struct block_device dev;
	u8 blocks[5][B];
	unsigned int flushes;
	bool fail_flush;
} mini_disk;

static int mini_read(struct block_device *dev, u64 sector, void *dst)
{
	(void)dev;
	memcpy(dst, mini_disk.blocks[sector / SECTORS] + sector % SECTORS * BLK_SECTOR_SIZE,
	       BLK_SECTOR_SIZE);
	return 0;
}

static int mini_write(struct block_device *dev, u64 sector, const void *src)
{
	(void)dev;
	memcpy(mini_disk.blocks[sector / SECTORS] + sector % SECTORS * BLK_SECTOR_SIZE,
	       src, BLK_SECTOR_SIZE);
	return 0;
}

static int mini_flush(struct block_device *dev)
{
	(void)dev;
	mini_disk.flushes++;
	return mini_disk.fail_flush ? -EIO : 0;
}

static void format_mini_disk(void)
{
	struct mxfs_disk_inode root;

	memset(&mini_disk, 0, sizeof(mini_disk));
	mini_disk.dev.sectors = 5 * SECTORS;
	mini_disk.dev.read_sector = mini_read;
	mini_disk.dev.write_sector = mini_write;
	mini_disk.dev.flush = mini_flush;

	mxfs_put_le32(mini_disk.blocks[0] + MXFS_SB_MAGIC, MXFS_MAGIC);
	mxfs_put_le32(mini_disk.blocks[0] + MXFS_SB_VERSION, MXFS_VERSION);
	mxfs_put_le32(mini_disk.blocks[0] + MXFS_SB_BLOCK_SIZE, B);
	mxfs_put_le32(mini_disk.blocks[0] + MXFS_SB_INODE_SIZE, MXFS_INODE_SIZE);
	mxfs_put_le64(mini_disk.blocks[0] + MXFS_SB_BLOCK_COUNT, 5);
	mxfs_put_le64(mini_disk.blocks[0] + MXFS_SB_INODE_COUNT, 1);
	mxfs_put_le64(mini_disk.blocks[0] + MXFS_SB_BLOCK_BITMAP_START, 1);
	mxfs_put_le64(mini_disk.blocks[0] + MXFS_SB_INODE_BITMAP_START, 2);
	mxfs_put_le64(mini_disk.blocks[0] + MXFS_SB_INODE_TABLE_START, 3);
	mxfs_put_le64(mini_disk.blocks[0] + MXFS_SB_DATA_START, 4);
	mxfs_put_le64(mini_disk.blocks[0] + MXFS_SB_ROOT_INO, MXFS_ROOT_INO);

	memset(mini_disk.blocks[1], 0xff, B);
	mini_disk.blocks[1][0] = 0xef;
	memset(mini_disk.blocks[2], 0xff, B);
	mxfs_inode_init(&root, MXFS_ROOT_MODE);
	mxfs_inode_encode(mini_disk.blocks[3], &root);
}

static void sync_mounts_worker(void *arg)
{
	(void)arg;
	struct path mnt2_pt, mnt2_root;

	/* 1. 当前 /disk 已在 failed_reclaim 中冻结，再挂第二个正常 MXFS 实例：
	 *    vfs_sync_all 必须返回 -EIO，同时继续刷新第二个正常实例。 */
	format_mini_disk();
	check(!vfs_mkdir_path(&vfs_root, &vfs_root, "/tmp/mnt2", 0755) &&
	      !path_walk(&vfs_root, &vfs_root, "/tmp/mnt2", 0, &mnt2_pt) &&
	      !mxfs_mount(&mini_disk.dev, &mnt2_pt) &&
	      !path_walk(&vfs_root, &vfs_root, "/tmp/mnt2", 0, &mnt2_root),
	      "mount second MXFS instance for multi-mount vfs_sync_all");

	unsigned int d1_flushes = disk.flushes;
	mini_disk.flushes = 0;
	check(vfs_sync_all() == -EIO && disk.flushes == d1_flushes && mini_disk.flushes == 1,
	      "vfs_sync_all preserves frozen mount error and still syncs healthy sibling mount");

	/* 2. 第二个实例自身 Flush 失败时，同样传播错误并进入冻结态。 */
	mini_disk.fail_flush = true;
	check(vfs_sync_all() == -EIO && mini_disk.flushes == 2,
	      "vfs_sync_all propagates flush failure on second mount");
	mini_disk.fail_flush = false;
	check(vfs_sync_all() == -EIO && mini_disk.flushes == 2,
	      "frozen second mount stays frozen on subsequent vfs_sync_all");

	vfs_umount_tree(mnt2_root.mnt);
	/* 重新挂载健康的第二个实例，后面在卸载冻结的 /disk 后验证正常同步。 */
	format_mini_disk();
	check(!mxfs_mount(&mini_disk.dev, &mnt2_pt) &&
	      !path_walk(&vfs_root, &vfs_root, "/tmp/mnt2", 0, &mnt2_root),
	      "remount clean MXFS instance");
	mini_disk.flushes = 0;
	check(vfs_sync_all() == -EIO && mini_disk.flushes == 1,
	      "clean mount flushes even when earlier mount is frozen");
	vfs_umount_tree(mnt2_root.mnt);
	check(!vfs_unlink_path(&vfs_root, &vfs_root, "/tmp/mnt2", AT_REMOVEDIR) &&
	      !mini_disk.dev.claimed, "cleanup second MXFS mountpoint");
}

static void sync_healthy_worker(void *arg)
{
	(void)arg;
	struct path mnt_pt, mnt_root;

	check(!vfs_sync_all(), "vfs_sync_all succeeds with only ramfs and procfs mounted");
	format_mini_disk();
	check(!path_walk(&vfs_root, &vfs_root, "/disk", 0, &mnt_pt) &&
	      !mxfs_mount(&mini_disk.dev, &mnt_pt) &&
	      !path_walk(&vfs_root, &vfs_root, "/disk", 0, &mnt_root),
	      "mount healthy MXFS for clean vfs_sync_all");
	mini_disk.flushes = 0;
	check(!vfs_sync_all() && mini_disk.flushes == 1,
	      "vfs_sync_all flushes healthy MXFS mount and returns 0");
	vfs_umount_tree(mnt_root.mnt);
}

static void mounted_files(void)
{
	struct mount_test test = { 0 };

	workers(sync_healthy_worker, NULL, 1);
	if (path_walk(&vfs_root, &vfs_root, "/disk", 0, &test.mountpoint)) {
		check(false, "find memory disk mountpoint");
		return;
	}
	workers(mount_memory, &test, 1);
	check(test.ok, "mount memory MXFS");
	if (!test.ok)
		return;
	disk.pause = true;
	workers(race_lookup, &test, 4);
	test.next = 0;
	disk.pause = true;
	workers(race_open, &test, 4);
	workers(verify_mount, &test, 1);
	test.next = 0;
	workers(race_replace, &test, 2);
	check(test.ok && test.next == 2, "recreate during unlink keeps old and new files separate");
	test.ok = true;
	test.next = 0;
	workers(race_truncate, &test, 2);
	check(test.ok && test.next == 2, "append sees new EOF after concurrent truncate");
	workers(failed_reclaim, &test, 1);
	workers(sync_mounts_worker, NULL, 1);
	vfs_umount_tree(test.root.mnt);
	check(!disk.dev.claimed, "quiescent teardown releases device");
}

void test_mxfs_file(void)
{
	/* 常驻 ramfs/procfs 缓存在内存基线之前预热。 */
	struct inode *node;

	check(!vfs_lookup(root_inode, "/disk", &node) && !vfs_lookup(root_inode, "/tmp", &node) &&
	      !vfs_lookup(root_inode, "/proc/uptime", &node), "prepare VFS test paths");
	u64 pages = buddy_free_pages();
	size_t objects = slab_allocated_objects();
	struct concurrent ctx = { 0 };

	if (!boot_disk || boot_disk->sectors != BLOCKS * SECTORS) {
		check(false, "file tests require the private 1152-block image");
		return;
	}
	disk.dev.sectors = BLOCKS * SECTORS;
	disk.dev.read_sector = read_sector;
	disk.dev.write_sector = write_sector;
	disk.dev.flush = flush;
	for (unsigned int i = 0; i < BLOCKS; i++) {
		disk.blocks[i] = kzalloc(B);
		if (!disk.blocks[i]) {
			check(false, "allocate test disk");
			goto out;
		}
	}
	workers(serial, NULL, 1);
	workers(prepare_workers, &ctx, 1);
	workers(update_region, &ctx, 3);
	check(!ctx.failed && ctx.next == 3, "concurrent unaligned RMW preserves neighboring regions");
	mxfs_destroy(ctx.fs);
	mounted_files();
out:
	for (unsigned int i = 0; i < BLOCKS; i++)
		kfree(disk.blocks[i]);
	check(pages == buddy_free_pages() && objects == slab_allocated_objects(),
	      "release file requests, leaves, disk and worker tasks");
}

/* 两次独立启动共用同一套字节预期。宿主机另行解析镜像，不依赖内核的查找实现。 */
static bool populate(struct mxfs *fs)
{
	for (u64 expected = 2; expected <= 4; expected++) {
		u64 ino;

		if (mxfs_inode_create(fs, REG, &ino, NULL) || ino != expected)
			return false;
	}
	for (size_t i = 0; i < sizeof(data); i++)
		data[i] = i * 37 + 11;
	if (mxfs_file_write(fs, 2, 0, data, 2 * B + 31) != 2 * B + 31 ||
	    mxfs_file_write(fs, 2, 0, "MX", 2) != 2 ||
	    mxfs_file_write(fs, 2, B - 4, "boundary!", 9) != 9 ||
	    mxfs_file_write(fs, 2, 2 * B + 31, "tail", 4) != 4 ||
	    mxfs_file_write(fs, 3, AT(256), "sparse", 6) != 6)
		return false;

	/* 逆序插入使升高后的首个索引键再次改变。 */
	for (int i = 15; i >= 1; i -= 2)
		if (mxfs_file_write(fs, 3, AT(i) + 13, "v", 1) != 1)
			return false;
	/* 与 300 互质的步长，无重复地打乱插入顺序，强制分裂后继续在两侧插入。 */
	for (unsigned int i = 0; i < 300; i++) {
		unsigned int j = i * 137 % 300;
		u8 value = 1 + j % 251;
		u64 offset = AT(2 * j + 1) + 3;

		if (mxfs_file_write(fs, 4, offset, &value, 1) != 1 ||
		    mxfs_file_read(fs, 4, offset, buf, 1) != 1 || buf[0] != value)
			return false;
	}
	return true;
}

static bool verify_file(struct mxfs *fs, u64 ino, size_t size, u64 blocks, u16 indexes)
{
	struct mxfs_disk_inode inode;

	if (mxfs_inode_read(fs, ino, &inode) || inode.size != size || inode.blocks != blocks ||
	    inode.extent_root.header.depth != (indexes != 0) ||
	    inode.extent_root.header.entries != (indexes ? indexes : 1))
		return false;
	if (indexes && inode.extent_root.indexes[0].logical_start != 1)
		return false;
	for (size_t off = 0; off < size; off += sizeof(buf)) {
		size_t n = size - off < sizeof(buf) ? size - off : sizeof(buf);

		memset(data, 0, sizeof(data));
		if (ino == 2) {
			for (size_t i = 0; i < 2 * B + 31; i++)
				data[i] = i * 37 + 11;
			memcpy(data, "MX", 2);
			memcpy(data + B - 4, "boundary!", 9);
			memcpy(data + 2 * B + 31, "tail", 4);
		} else {
			for (size_t i = 0; i < n; i += B) {
				unsigned int logical = (off + i) / B;

				if (ino == 3 && logical == 256)
					memcpy(data + i, "sparse", 6);
				if (ino == 3 && logical <= 15 && logical % 2)
					data[i + 13] = 'v';
				if (ino == 4 && logical % 2)
					data[i + 3] = 1 + (logical / 2) % 251;
			}
		}
		if (mxfs_file_read(fs, ino, off, buf, sizeof(buf)) != (ssize_t)n ||
		    memcmp(buf, data, n))
			return false;
	}
	return mxfs_file_read(fs, ino, size, buf, 1) == 0;
}

static void persistence(void *arg)
{
	struct mxfs *fs;
	bool readback = *(bool *)arg;
	struct mxfs_space space;

	if (!boot_disk || boot_disk->sectors != BLOCKS * SECTORS || mxfs_init(boot_disk, &fs)) {
		check(false, "open file persistence disk");
		return;
	}
	if (!readback)
		check(free_is(fs, BLOCKS - FIRST) && populate(fs), "create and populate three files");
	check(verify_file(fs, 2, 2 * B + 35, 3, 0), "dense file contents, overwrites and append");
	check(verify_file(fs, 3, AT(256) + 6, 10, 1), "sparse file, descending insert and first key");
	check(verify_file(fs, 4, AT(599) + 4, 302, 2), "permuted mapping and cross-leaf reads");
	check(!mxfs_get_space(fs, &space) && space.free_blocks == BLOCKS - FIRST - 315 &&
	      space.free_inodes == BLOCKS / 4 - 4, "exact persistent data, leaf and inode counts");
	mxfs_destroy(fs);
}

void test_mxfs_file_write(void)
{
	bool readback = false;

	workers(persistence, &readback, 1);
}

void test_mxfs_file_readback(void)
{
	bool readback = true;

	workers(persistence, &readback, 1);
}
