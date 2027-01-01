#include <minux/block.h>
#include <minux/buddy.h>
#include <minux/errno.h>
#include <minux/irq.h>
#include <minux/limits.h>
#include <minux/mxfs.h>
#include <minux/slab.h>
#include <minux/string.h>
#include <minux/task.h>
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
} disk;

static int read_sector(struct block_device *dev, u64 sector, void *dst)
{
	(void)dev;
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
	struct mxfs_inode inode = { 0 };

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
		struct mxfs_inode inode = { 0 };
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
	struct mxfs_inode inode = { 0 };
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
	mxfs_destroy(fs);
}

static void split_first_leaf(void)
{
	struct mxfs *fs = new_file(400);
	struct mxfs_inode inode = { 0 };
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
	struct mxfs_inode inode = { 0 };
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
	struct mxfs_inode inode = { 0 };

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

void test_mxfs_file(void)
{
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
	struct mxfs_inode inode;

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
