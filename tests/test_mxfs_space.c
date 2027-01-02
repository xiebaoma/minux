#include <minux/block.h>
#include <minux/buddy.h>
#include <minux/byteorder.h>
#include <minux/errno.h>
#include <minux/limits.h>
#include <minux/mxfs.h>
#include <minux/slab.h>
#include <minux/string.h>
#include <minux/task.h>
#include "test.h"

#define SECTORS MXFS_SECTORS_PER_BLOCK
#define BITS MXFS_BITS_PER_BLOCK
#define FIRST (BITS - 3)

/* 稀疏设备只存块 0..5 和最后四个数据块。两张位图各有四个跨块的空闲位。 */
static struct {
	struct block_device dev;
	u8 metadata[6][MXFS_BLOCK_SIZE];
	u8 data[4][MXFS_BLOCK_SIZE];
	u64 trace[2 * SECTORS];
	unsigned int reads, writes, flushes, flushed_at;
	unsigned int fail_read, fail_write;
	bool fail_flush;
} disk;

static u8 *sector_data(u64 sector)
{
	u64 block = sector / SECTORS;
	unsigned int offset = sector % SECTORS * BLK_SECTOR_SIZE;

	if (block < 6)
		return disk.metadata[block] + offset;
	if (block >= FIRST && block <= BITS)
		return disk.data[block - FIRST] + offset;
	return NULL;
}

static int read_sector(struct block_device *dev, u64 sector, void *buf)
{
	u8 *src = sector_data(sector);

	(void)dev;
	if (++disk.reads == disk.fail_read || !src)
		return -EIO;
	memcpy(buf, src, BLK_SECTOR_SIZE);
	return 0;
}

static int write_sector(struct block_device *dev, u64 sector, const void *buf)
{
	u8 *dst = sector_data(sector);

	(void)dev;
	if (disk.writes < 2 * SECTORS)
		disk.trace[disk.writes] = sector;
	if (++disk.writes == disk.fail_write || !dst)
		return -EIO;
	memcpy(dst, buf, BLK_SECTOR_SIZE);
	return 0;
}

static int flush(struct block_device *dev)
{
	(void)dev;
	disk.flushes++;
	disk.flushed_at = disk.writes;
	return disk.fail_flush ? -ETIMEDOUT : 0;
}

static void make_super(const u64 fields[7])
{
	/* v1 超级块前四项为 u32，其后为 u64。 */
	const u32 header[] = { MXFS_MAGIC, MXFS_VERSION, MXFS_BLOCK_SIZE, MXFS_INODE_SIZE };

	memset(&disk, 0, sizeof(disk));
	disk.dev.sectors = fields[0] * SECTORS;
	disk.dev.read_sector = read_sector;
	disk.dev.write_sector = write_sector;
	disk.dev.flush = flush;
	for (size_t i = 0; i < sizeof(header) / sizeof(header[0]); i++) {
		u32 field = cpu_to_le32(header[i]);
		memcpy(disk.metadata[0] + i * 4, &field, 4);
	}
	for (size_t i = 0; i < 7; i++) {
		u64 field = cpu_to_le64(fields[i]);
		memcpy(disk.metadata[0] + 16 + i * 8, &field, 8);
	}
}

static void write_root_inode(u64 table_block)
{
	struct mxfs_disk_inode root;

	mxfs_inode_init(&root, MXFS_ROOT_MODE);
	mxfs_inode_encode(disk.metadata[table_block], &root);
}

static void format_disk(void)
{
	make_super((const u64[]){ BITS + 1, BITS + 1, 1, 3, 5, 2054, 1 });
	for (int i = 1; i <= 4; i += 2) {
		memset(disk.metadata[i], 0xff, MXFS_BLOCK_SIZE);
		memset(disk.metadata[i + 1], 0xff, MXFS_BLOCK_SIZE);
		disk.metadata[i][MXFS_BLOCK_SIZE - 1] = 0x1f;
		disk.metadata[i + 1][0] = 0xfe;
	}
	write_root_inode(5);
}

static bool wrote(u64 data, u64 bitmap)
{
	unsigned int n = data ? 2 * SECTORS : SECTORS;
	bool ok = disk.writes == n && disk.flushes == 1 && disk.flushed_at == n;

	for (unsigned int i = 0; i < n; i++) {
		u64 block = data && i < SECTORS ? data : bitmap;
		ok &= disk.trace[i] == block * SECTORS + i % SECTORS;
	}
	disk.writes = disk.flushes = 0;
	return ok;
}

static bool space_is(struct mxfs *fs, u64 blocks, u64 inodes)
{
	struct mxfs_space space;

	return !mxfs_get_space(fs, &space) &&
	       space.free_blocks == blocks && space.free_inodes == inodes;
}

static void reject_init(int error, const char *what)
{
	struct mxfs *fs;

	check(mxfs_init(&disk.dev, &fs) == error && !fs && !disk.writes && !disk.flushes, what);
	mxfs_destroy(fs);
}

static void test_bad_images(void)
{
	format_disk();
	disk.dev.read_only = true;
	reject_init(-EROFS, "reject read-only device before writing");
	disk.dev.read_only = false;
	disk.dev.flush = NULL;
	reject_init(-ENOTSUP, "reject device without flush");
	format_disk();
	disk.fail_read = 2;
	reject_init(-EIO, "propagate superblock read failure");
	format_disk();
	disk.fail_read = SECTORS + 2;
	reject_init(-EIO, "propagate block bitmap read failure");
	format_disk();
	disk.fail_read = 4 * SECTORS + 3;
	reject_init(-EIO, "propagate partial read of the last inode bitmap block");
	format_disk();
	disk.fail_read = 5 * SECTORS + 1;
	reject_init(-EIO, "propagate root inode read failure");
	for (int i = 1; i <= 4; i++) {
		format_disk();
		disk.metadata[i][0] &= i % 2 ? 0xfe : 0xfd;
		reject_init(-EINVAL, "reject clear reserved or padding bits in either bitmap");
	}
	format_disk();
	memset(disk.metadata[5], 0, MXFS_INODE_SIZE);
	reject_init(-EINVAL, "reject uninitialized root inode from pre-v6.5 images");
	format_disk();
	struct test_held_page *held = test_hold_all_but(2);
	reject_init(-ENOMEM, "unwind partial initialization under memory pressure");
	test_release_held(held);
}

static void test_minimum(void)
{
	struct mxfs *fs;
	u64 number = 123;

	make_super((const u64[]){ 5, 1, 1, 2, 3, 4, 1 });
	memset(disk.metadata[1], 0xff, MXFS_BLOCK_SIZE);
	memset(disk.metadata[2], 0xff, MXFS_BLOCK_SIZE);
	disk.metadata[1][0] = 0xef;
	write_root_inode(3);
	int err = mxfs_init(&disk.dev, &fs);
	check(!err && space_is(fs, 1, 0) && mxfs_alloc_inode(fs, &number) == -ENOSPC && !number &&
	      !mxfs_alloc_block(fs, &number) && number == 4 && space_is(fs, 0, 0) &&
	      !mxfs_free_block(fs, 4) && space_is(fs, 1, 0), "minimum disk has only the root inode");
	mxfs_destroy(fs);
}

static void test_allocation(void)
{
	static const u8 zero[MXFS_BLOCK_SIZE];
	struct mxfs *fs;
	u64 block, ino;

	format_disk();
	int err = mxfs_init(&disk.dev, &fs);
	check(!err && space_is(fs, 4, 4), "count free bits across both bitmap blocks");
	if (err)
		return;
	check(mxfs_free_block(fs, 2053) == -EINVAL && mxfs_free_block(fs, BITS + 1) == -EINVAL &&
	      mxfs_free_inode(fs, 0) == -EINVAL && mxfs_free_inode(fs, 1) == -EINVAL &&
	      mxfs_free_inode(fs, BITS + 2) == -EINVAL && mxfs_free_block(fs, ULLONG_MAX) == -EINVAL &&
	      mxfs_alloc_inode(fs, NULL) == -EINVAL && mxfs_alloc_block(fs, NULL) == -EINVAL &&
	      !disk.writes && !disk.flushes && space_is(fs, 4, 4), "invalid requests change nothing");

	for (u64 bit = FIRST; bit <= BITS; bit++) {
		unsigned int page = bit / BITS;

		check(!mxfs_alloc_block(fs, &block) && block == bit && wrote(bit, 1 + page),
		      "clear data then write one block bitmap page and flush");
		check(!mxfs_alloc_inode(fs, &ino) && ino == bit + 1 && wrote(0, 3 + page),
		      "allocate one-based inode and flush only its bitmap page");
		if (bit == FIRST) {
			memset(disk.data[0], 0xa5, MXFS_BLOCK_SIZE);
			check(!mxfs_free_block(fs, FIRST) && wrote(0, 1) && disk.data[0][0] == 0xa5 &&
			      !mxfs_free_inode(fs, FIRST + 1) && wrote(0, 3),
			      "free leaves data intact and does not rewind either cursor");
			check(mxfs_free_block(fs, FIRST) == -EINVAL &&
			      mxfs_free_inode(fs, FIRST + 1) == -EINVAL && !disk.writes && !disk.flushes,
			      "double free performs no I/O");
		}
	}
	check(space_is(fs, 1, 1) && !mxfs_alloc_block(fs, &block) && block == FIRST &&
	      !memcmp(disk.data[0], zero, MXFS_BLOCK_SIZE) &&
	      !mxfs_alloc_inode(fs, &ino) && ino == FIRST + 1 && space_is(fs, 0, 0),
	      "wrap both cursors and clear every byte of reused data");
	unsigned int writes = disk.writes, flushes = disk.flushes;
	check(mxfs_alloc_block(fs, &block) == -ENOSPC && !block &&
	      mxfs_alloc_inode(fs, &ino) == -ENOSPC && !ino &&
	      disk.writes == writes && disk.flushes == flushes, "exhaustion returns no number or write");
	/* 游标已在 FIRST + 1，唯一的空位在游标之前。 */
	check(!mxfs_free_block(fs, FIRST) && !mxfs_free_inode(fs, FIRST + 1) &&
	      !mxfs_alloc_block(fs, &block) && block == FIRST &&
	      !mxfs_alloc_inode(fs, &ino) && ino == FIRST + 1 && space_is(fs, 0, 0),
	      "scan past a full suffix and reuse the only hole before the cursor");
	check(disk.reads == 6 * SECTORS, "load superblock, both bitmaps and root inode once");
	mxfs_destroy(fs);
}

static void test_failure(unsigned int fail_write, bool freeing)
{
	struct mxfs_space space;
	struct mxfs *fs;
	u64 block = 123, ino = 123;

	format_disk();
	int err = mxfs_init(&disk.dev, &fs);
	check(!err, "initialize fault injection fixture");
	if (err)
		return;
	disk.fail_write = fail_write;
	disk.fail_flush = !fail_write;
	err = freeing ? mxfs_free_inode(fs, 2) : mxfs_alloc_block(fs, &block);
	check(err == (fail_write ? -EIO : -ETIMEDOUT) && (freeing || !block) &&
	      disk.flushes == !fail_write, "propagate mid-write or flush failure without a result");
	unsigned int writes = disk.writes, flushes = disk.flushes;
	check(mxfs_alloc_block(fs, &block) == -EIO && !block &&
	      mxfs_alloc_inode(fs, &ino) == -EIO && !ino && mxfs_free_block(fs, FIRST) == -EIO &&
	      mxfs_free_inode(fs, 2) == -EIO && mxfs_get_space(fs, &space) == -EIO &&
	      disk.writes == writes && disk.flushes == flushes, "freeze both maps after I/O failure");
	mxfs_destroy(fs);
}

static void memory_tests(void *arg)
{
	(void)arg;
	test_bad_images();
	test_minimum();
	test_allocation();
	test_failure(3, false);
	test_failure(SECTORS + 3, false);
	test_failure(0, false);
	test_failure(3, true);
	test_failure(0, true);
}

/* 两个任务各自持有一对编号，交替让出 CPU 后再回收。 */
struct claims {
	struct mxfs *fs;
	bool blocks[4], inodes[4];
	bool failed;
};

static void compete(void *arg)
{
	struct claims *live = arg;
	struct mxfs *fs = live->fs;

	for (int i = 0; i < 32; i++) {
		u64 block, ino;

		if (mxfs_alloc_block(fs, &block) || mxfs_alloc_inode(fs, &ino) ||
		    block < FIRST || block > BITS || ino <= FIRST || ino > BITS + 1)
			goto fail;
		unsigned long flags = arch_local_irq_save();
		bool *b = &live->blocks[block - FIRST], *n = &live->inodes[ino - FIRST - 1];

		if (*b || *n)
			live->failed = true;
		*b = *n = true;
		arch_local_irq_restore(flags);
		schedule();
		flags = arch_local_irq_save();
		*b = *n = false;
		arch_local_irq_restore(flags);
		if (mxfs_free_inode(fs, ino) || mxfs_free_block(fs, block))
			goto fail;
	}
	return;
fail:
	live->failed = true;
}

/* 从 idle 派发，所有线程退出后才归还共享参数。 */
static void run_workers(void (*entry)(void *), void *arg, unsigned int count)
{
	unsigned long flags = arch_local_irq_save();
	unsigned int created = 0;

	while (created < count && task_create(entry, arg))
		created++;
	check(created == count, "create MXFS test workers");
	if (created)
		task_idle_once();
	arch_local_irq_restore(flags);
}

void test_mxfs_space(void)
{
	u64 pages = buddy_free_pages();
	size_t objects = slab_allocated_objects();
	struct claims live = { 0 };

	run_workers(memory_tests, NULL, 1);
	format_disk();
	int err = mxfs_init(&disk.dev, &live.fs);
	check(!err, "initialize shared allocator");
	if (!err) {
		run_workers(compete, &live, 2);
		check(!live.failed && disk.flushes == 2 * 32 * 4 &&
		      disk.metadata[1][MXFS_BLOCK_SIZE - 1] == 0x1f && disk.metadata[2][0] == 0xfe &&
		      disk.metadata[3][MXFS_BLOCK_SIZE - 1] == 0x1f && disk.metadata[4][0] == 0xfe,
		      "concurrent allocations never overlap and all resources return to disk");
		mxfs_destroy(live.fs);
	}
	check(buddy_free_pages() == pages && slab_allocated_objects() == objects,
	      "reclaim all bitmap pages, temporary buffers and workers");
}

/* tests/test_mxfs.py 独占的 16 块镜像。第一次留下块 5 和 inode 3。 */
static void persistence(void *arg)
{
	bool readback = *(bool *)arg;
	struct mxfs *fs;
	u64 block, ino;

	if (!boot_disk || boot_disk->sectors != 16 * SECTORS || mxfs_init(boot_disk, &fs)) {
		check(false, "open private MXFS test disk");
		return;
	}
	if (!space_is(fs, readback ? 11 : 12, readback ? 2 : 3)) {
		check(false, "reconstruct free counts from disk");
		goto out;
	}
	check(!mxfs_alloc_block(fs, &block) && block == 4 &&
	      !mxfs_alloc_inode(fs, &ino) && ino == 2, "allocate first free numbers after boot");
	check(!mxfs_alloc_block(fs, &block) && block == (readback ? 6 : 5) &&
	      !mxfs_alloc_inode(fs, &ino) && ino == (readback ? 4 : 3), "skip persistent allocations");
	if (!readback)
		check(!mxfs_free_block(fs, 4) && !mxfs_free_inode(fs, 2), "persist free operations");
	check(space_is(fs, readback ? 9 : 11, readback ? 0 : 2), "free counts before shutdown");
out:
	mxfs_destroy(fs);
}

void test_mxfs_write(void)
{
	bool readback = false;

	run_workers(persistence, &readback, 1);
}

void test_mxfs_readback(void)
{
	bool readback = true;

	run_workers(persistence, &readback, 1);
}
