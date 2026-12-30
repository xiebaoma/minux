#include <asm/selftest.h>
#include <minux/block.h>
#include <minux/container_of.h>
#include <minux/errno.h>
#include <minux/limits.h>
#include <minux/mxfs.h>
#include <minux/string.h>
#include "test.h"

#define FIXTURE_SECTORS 32
#define WRITE_SECTOR    29
#define WRITE_COUNT     2
#define ERR_SECTOR      4

static struct memory_disk {
	struct block_device dev;
	unsigned int reads;
	unsigned int writes;
	unsigned int flushes;
	unsigned int fail_write_at;
	bool fail;
	u8 data[FIXTURE_SECTORS][BLK_SECTOR_SIZE];
} memory;

static int memory_read(struct block_device *dev, u64 sector, void *dst)
{
	struct memory_disk *disk = container_of(dev, struct memory_disk, dev);
	disk->reads++;
	if (disk->fail || sector >= FIXTURE_SECTORS) {
		memset(dst, 0xee, BLK_SECTOR_SIZE);
		return -EIO;
	}
	memcpy(dst, disk->data[sector], BLK_SECTOR_SIZE);
	return 0;
}

static int memory_write(struct block_device *dev, u64 sector, const void *src)
{
	struct memory_disk *disk = container_of(dev, struct memory_disk, dev);
	disk->writes++;
	if (disk->fail_write_at && --disk->fail_write_at == 0)
		return -EIO;
	if (disk->fail || sector >= FIXTURE_SECTORS) {
		/* 模拟后端写中途改写底层字节后报错，检验上层缓存不会保留旧值。 */
		if (sector < FIXTURE_SECTORS)
			disk->data[sector][0] ^= 0xff;
		return -EIO;
	}
	memcpy(disk->data[sector], src, BLK_SECTOR_SIZE);
	return 0;
}

static int memory_flush(struct block_device *dev)
{
	struct memory_disk *disk = container_of(dev, struct memory_disk, dev);

	disk->flushes++;
	return disk->fail ? -ETIMEDOUT : 0;
}

static u8 expected_byte(u64 sector, unsigned int offset)
{
	if (offset < 8)
		return sector >> (8 * offset);
	return sector * 37 + offset * 7 + offset / 256;
}

static u8 written_byte(u64 sector, unsigned int offset)
{
	if (offset < 8)
		return (sector ^ 0x6d696e7578777232ULL) >> (8 * offset);
	return (sector * 53 + offset * 19 + offset / 128) ^ 0xa5;
}

static void fill_written(u8 *dst, u64 sector, size_t count)
{
	for (size_t i = 0; i < count; i++)
		for (unsigned int j = 0; j < BLK_SECTOR_SIZE; j++)
			dst[i * BLK_SECTOR_SIZE + j] = written_byte(sector + i, j);
}

static bool matches(const u8 *data, u64 sector, size_t count)
{
	for (size_t i = 0; i < count; i++)
		for (unsigned int j = 0; j < BLK_SECTOR_SIZE; j++)
			if (data[i * BLK_SECTOR_SIZE + j] != expected_byte(sector + i, j))
				return false;
	return true;
}

static bool matches_written(const u8 *data, u64 sector, size_t count)
{
	for (size_t i = 0; i < count; i++)
		for (unsigned int j = 0; j < BLK_SECTOR_SIZE; j++)
			if (data[i * BLK_SECTOR_SIZE + j] != written_byte(sector + i, j))
				return false;
	return true;
}

static void check_read_device(struct block_device *dev, u64 expected_capacity)
{
	u8 bytes[3 * BLK_SECTOR_SIZE + 2];
	u8 *buf = bytes + 1; /* 任意内核缓冲区，包括非对齐地址。 */

	check(dev && dev->sectors == expected_capacity, "discover the full fixture capacity");
	if (!dev || dev->sectors != expected_capacity)
		return;
	u64 base = dev->sectors - FIXTURE_SECTORS;
	memset(bytes, 0xa5, sizeof(bytes));
	check(!blk_read(dev, base, 1, buf) && matches(buf, 0, 1), "raw read of first sector");
	check(!blk_read(dev, base + 4, 3, buf) && matches(buf, 4, 3), "three consecutive raw sectors");
	check(!blk_read_cached(dev, base + 29, 3, buf) && matches(buf, 29, 3), "cached read ending at capacity");
	check(!blk_read_cached(dev, base + 30, 2, buf) && matches(buf, 30, 2), "overlapping cached range");
	check(bytes[0] == 0xa5 && bytes[sizeof(bytes) - 1] == 0xa5, "reads respect caller buffer bounds");

	bool all_match = true;
	for (size_t i = 0; i < FIXTURE_SECTORS; i++) {
		u64 sector = (i * 13) % FIXTURE_SECTORS;
		if (blk_read(dev, base + sector, 1, buf) || !matches(buf, sector, 1))
			all_match = false;
	}
	check(all_match, "non-sequential reads across many queue ring wraps");

	memset(bytes, 0x5a, sizeof(bytes));
	check(blk_read(dev, dev->sectors, 1, buf) == -EINVAL &&
	      blk_read_cached(dev, dev->sectors - 1, 2, buf) == -EINVAL &&
	      blk_read(dev, ULLONG_MAX, 2, buf) == -EINVAL &&
	      blk_read_cached(dev, 1, SIZE_MAX, buf) == -EINVAL &&
	      buf[0] == 0x5a && buf[BLK_SECTOR_SIZE - 1] == 0x5a,
	      "reject out-of-range reads before copying any sector");
	check(!blk_read(dev, dev->sectors, 0, NULL) && blk_read(dev, base, 1, NULL) == -EINVAL,
	      "allow empty read at end and reject missing output buffer");
}

static void check_write_device(struct block_device *dev)
{
	struct block_device uninit = { 0 };
	u8 src_bytes[WRITE_COUNT * BLK_SECTOR_SIZE + 2];
	u8 dst_bytes[WRITE_COUNT * BLK_SECTOR_SIZE];
	u8 raw_bytes[WRITE_COUNT * BLK_SECTOR_SIZE];
	u8 *src = src_bytes + 1; /* 任意内核源缓冲区，包括非对齐地址。 */

	if (!dev || dev->sectors != FIXTURE_SECTORS)
		return;
	u64 base = dev->sectors - FIXTURE_SECTORS;

	memset(src_bytes, 0xcc, sizeof(src_bytes));
	check(blk_write(NULL, 0, 1, src) == -EINVAL &&
	      blk_write(&uninit, 0, 0, NULL) == -EINVAL &&
	      blk_write(dev, base, 1, NULL) == -EINVAL &&
	      blk_write(dev, dev->sectors, 1, src) == -EINVAL &&
	      blk_write(dev, dev->sectors - 1, 2, src) == -EINVAL &&
	      blk_write(dev, ULLONG_MAX, 2, src) == -EINVAL &&
	      blk_write(dev, 1, SIZE_MAX, src) == -EINVAL &&
	      !blk_write(dev, dev->sectors, 0, NULL) &&
	      !blk_read(dev, dev->sectors - 1, 1, dst_bytes) &&
	      matches(dst_bytes, FIXTURE_SECTORS - 1, 1),
	      "reject out-of-range writes and allow empty write at end");

	/* 先将专用扇区读入缓存，写入临时值后立即经缓存和后端分别读回。 */
	for (unsigned int j = 0; j < BLK_SECTOR_SIZE; j++)
		src[j] = ~written_byte(WRITE_SECTOR, j);
	check(!blk_read_cached(dev, base + WRITE_SECTOR, 1, dst_bytes) &&
	      matches(dst_bytes, WRITE_SECTOR, 1) &&
	      !blk_write(dev, base + WRITE_SECTOR, 1, src) &&
	      !blk_read_cached(dev, base + WRITE_SECTOR, 1, dst_bytes) &&
	      !blk_read(dev, base + WRITE_SECTOR, 1, raw_bytes) &&
	      !memcmp(dst_bytes, src, BLK_SECTOR_SIZE) &&
	      !memcmp(raw_bytes, src, BLK_SECTOR_SIZE),
	      "cached sector write updates read cache and backend immediately");

	/* 驱逐第 2 个专用扇区的同槽项，覆盖“缓存命中 + 未命中”跨扇区非对齐写入。 */
	src_bytes[0] = 0x5a;
	src_bytes[sizeof(src_bytes) - 1] = 0x5a;
	fill_written(src, WRITE_SECTOR, WRITE_COUNT);
	check(!blk_read_cached(dev, base + WRITE_SECTOR + 1 - BLK_CACHE_SLOTS, 1, dst_bytes) &&
	      matches(dst_bytes, WRITE_SECTOR + 1 - BLK_CACHE_SLOTS, 1) &&
	      !blk_write(dev, base + WRITE_SECTOR, WRITE_COUNT, src) &&
	      src_bytes[0] == 0x5a && src_bytes[sizeof(src_bytes) - 1] == 0x5a &&
	      !blk_read_cached(dev, base + WRITE_SECTOR, WRITE_COUNT, dst_bytes) &&
	      !blk_read(dev, base + WRITE_SECTOR, WRITE_COUNT, raw_bytes) &&
	      matches_written(dst_bytes, WRITE_SECTOR, WRITE_COUNT) &&
	      matches_written(raw_bytes, WRITE_SECTOR, WRITE_COUNT),
	      "multi-sector unaligned write across cached and uncached sectors");

	/* 核对两侧哨兵扇区未受污染，且驱逐缓存后重新读回仍为新内容。 */
	check(!blk_read(dev, base + WRITE_SECTOR - 1, 1, raw_bytes) &&
	      matches(raw_bytes, WRITE_SECTOR - 1, 1) &&
	      !blk_read(dev, base + WRITE_SECTOR + WRITE_COUNT, 1, raw_bytes) &&
	      matches(raw_bytes, WRITE_SECTOR + WRITE_COUNT, 1) &&
	      !blk_read_cached(dev, base + WRITE_SECTOR - BLK_CACHE_SLOTS, WRITE_COUNT, dst_bytes) &&
	      matches(dst_bytes, WRITE_SECTOR - BLK_CACHE_SLOTS, WRITE_COUNT) &&
	      !blk_read_cached(dev, base + WRITE_SECTOR, WRITE_COUNT, dst_bytes) &&
	      matches_written(dst_bytes, WRITE_SECTOR, WRITE_COUNT),
	      "writes preserve neighboring sectors and survive cache eviction");
}

static void init_memory_disk(void)
{
	memset(&memory, 0, sizeof(memory));
	memory.dev.read_sector = memory_read;
	memory.dev.write_sector = memory_write;
	memory.dev.sectors = FIXTURE_SECTORS;
}

void test_mxfs_block(void)
{
	static u8 buf[MXFS_BLOCK_SIZE];
	struct block_device *dev = &memory.dev;
	struct mxfs_layout layout = { .data_start = 123 };

	init_memory_disk();
	dev->flush = memory_flush;
	fill_written(buf, 24, 8);
	check(!mxfs_write_block(dev, 3, buf) && memory.writes == 8 &&
	      memory.data[23][0] == 0 && memory.flushes == 0,
	      "write eight sectors without an implicit flush");
	memset(buf, 0, sizeof(buf));
	check(!blk_read(dev, 24, 8, buf) && matches_written(buf, 24, 8),
	      "MXFS block 3 maps to sectors 24 through 31");
	memset(buf, 0, sizeof(buf));
	check(!mxfs_read_block(dev, 3, buf) && matches_written(buf, 24, 8) && memory.reads == 16,
	      "read the last complete MXFS block");
	check(!mxfs_flush(dev) && memory.flushes == 1, "explicit MXFS flush");

	dev->sectors--;
	check(mxfs_read_block(dev, 3, buf) == -EINVAL &&
	      mxfs_write_block(dev, 3, buf) == -EINVAL &&
	      mxfs_read_block(dev, 1ULL << 61, buf) == -EINVAL &&
	      mxfs_write_block(dev, ULLONG_MAX, buf) == -EINVAL &&
	      memory.reads == 16 && memory.writes == 8,
	      "reject partial and overflowing blocks before I/O");
	dev->sectors++;
	dev->read_only = true;
	check(mxfs_write_block(dev, 0, buf) == -EROFS, "MXFS respects read-only devices");
	dev->read_only = false;
	memory.fail = true;
	check(mxfs_read_super(dev, &layout) == -EIO && layout.data_start == 123 &&
	      mxfs_write_block(dev, 0, buf) == -EIO && mxfs_flush(dev) == -ETIMEDOUT,
	      "propagate read/write/flush errors without publishing a layout");
}

void test_memory_block(void)
{
	u8 buf[2 * BLK_SECTOR_SIZE];
	u8 src[2 * BLK_SECTOR_SIZE];
	unsigned int reads, writes;

	init_memory_disk();
	for (size_t sector = 0; sector < FIXTURE_SECTORS; sector++)
		for (size_t j = 0; j < BLK_SECTOR_SIZE; j++)
			memory.data[sector][j] = expected_byte(sector, j);
	check_read_device(&memory.dev, FIXTURE_SECTORS);

	reads = memory.reads;
	check(!blk_read_cached(&memory.dev, 0, 1, buf) &&
	      !blk_read_cached(&memory.dev, 0, 1, buf) && memory.reads == reads + 1,
	      "cache hit avoids a backend request");
	check(!blk_read_cached(&memory.dev, BLK_CACHE_SLOTS, 1, buf) &&
	      matches(buf, BLK_CACHE_SLOTS, 1) && !blk_read_cached(&memory.dev, 0, 1, buf) &&
	      matches(buf, 0, 1) && memory.reads == reads + 3,
	      "fixed slot evicts and reloads the original sector");
	memory.fail = true;
	memset(buf, 0x5a, sizeof(buf));
	check(blk_read_cached(&memory.dev, BLK_CACHE_SLOTS, 1, buf) == -EIO && buf[0] == 0x5a,
	      "failed cache fill does not publish partial backend data");
	memory.fail = false;
	check(!blk_read_cached(&memory.dev, 0, 1, buf) && matches(buf, 0, 1) &&
	      !blk_read_cached(&memory.dev, BLK_CACHE_SLOTS, 1, buf) && matches(buf, BLK_CACHE_SLOTS, 1),
	      "retry after error reloads both conflicting sectors");
	reads = memory.reads;
	check(blk_read(&memory.dev, 31, 2, buf) == -EINVAL && memory.reads == reads,
	      "range validation precedes backend I/O");

	check(blk_flush(NULL) == -EINVAL && blk_flush(&memory.dev) == -ENOTSUP,
	      "reject missing device and unsupported flush");
	memory.dev.flush = memory_flush;
	check_write_device(&memory.dev);
	check(memory.flushes == 0, "writes do not implicitly flush the device");
	check(!blk_flush(&memory.dev) && memory.flushes == 1, "explicit flush reaches backend once");
	memory.fail = true;
	check(blk_flush(&memory.dev) == -ETIMEDOUT, "propagate backend flush timeout");
	memory.fail = false;

	/* 命中缓存的扇区写入后直接更新缓存；同槽位未缓存扇区写入不驱逐已有缓存。 */
	check(!blk_read_cached(&memory.dev, 0, 1, buf) && matches(buf, 0, 1),
	      "prime sector 0 in cache before write tracking");
	reads = memory.reads;
	writes = memory.writes;
	fill_written(src, 0, 1);
	check(!blk_write(&memory.dev, 0, 1, src) &&
	      !blk_read_cached(&memory.dev, 0, 1, buf) &&
	      matches_written(buf, 0, 1) &&
	      memory.writes == writes + 1 && memory.reads == reads,
	      "writing a cached sector updates its slot without extra backend reads");

	reads = memory.reads;
	writes = memory.writes;
	fill_written(src, BLK_CACHE_SLOTS, 1);
	check(!blk_write(&memory.dev, BLK_CACHE_SLOTS, 1, src) &&
	      !blk_read_cached(&memory.dev, 0, 1, buf) &&
	      matches_written(buf, 0, 1) &&
	      memory.writes == writes + 1 && memory.reads == reads &&
	      !blk_read(&memory.dev, BLK_CACHE_SLOTS, 1, buf) &&
	      matches_written(buf, BLK_CACHE_SLOTS, 1),
	      "writing an uncached conflicting sector keeps the cached peer intact");

	writes = memory.writes;
	check(blk_write(&memory.dev, 31, 2, src) == -EINVAL && memory.writes == writes,
	      "write range validation precedes backend I/O");

	/* 只读标志与缺失写回调均返回 -EROFS，且不触碰后端或已有缓存。 */
	memset(src, 0xee, BLK_SECTOR_SIZE);
	reads = memory.reads;
	writes = memory.writes;
	memory.dev.read_only = true;
	check(blk_write(&memory.dev, 0, 1, src) == -EROFS &&
	      blk_write(&memory.dev, FIXTURE_SECTORS, 0, NULL) == -EROFS &&
	      memory.writes == writes &&
	      !blk_read_cached(&memory.dev, 0, 1, buf) &&
	      matches_written(buf, 0, 1) && memory.reads == reads &&
	      !blk_read(&memory.dev, 0, 1, buf) && matches_written(buf, 0, 1),
	      "read_only flag rejects writes without disturbing cache or backend");

	memory.dev.read_only = false;
	memory.dev.write_sector = NULL;
	check(blk_write(&memory.dev, 0, 1, src) == -EROFS && memory.writes == writes,
	      "missing write_sector callback also reports EROFS");
	memory.dev.write_sector = memory_write;

	/* 后端写入失败必须使命中缓存失效，恢复后重新从后端装载真实内容。 */
	memory.fail = true;
	check(blk_write(&memory.dev, 0, 1, src) == -EIO,
	      "propagate backend write error");
	memory.fail = false;
	reads = memory.reads;
	check(!blk_read_cached(&memory.dev, 0, 1, buf) &&
	      memory.reads == reads + 1 &&
	      buf[0] == (u8)(written_byte(0, 0) ^ 0xff) &&
	      buf[1] == written_byte(0, 1),
	      "failed write invalidates cached sector and forces backend reload");

	/* 多扇区写中途失败：首扇区新值已更新，失败扇区的旧缓存被失效并回退重读。 */
	check(!blk_read_cached(&memory.dev, 1, 2, buf) && matches(buf, 1, 2),
	      "prime two consecutive sectors in cache before partial write failure");
	fill_written(src, 1, 2);
	memory.fail_write_at = 2;
	check(blk_write(&memory.dev, 1, 2, src) == -EIO,
	      "stop multi-sector write when the second sector fails");
	reads = memory.reads;
	check(!blk_read_cached(&memory.dev, 1, 1, buf) &&
	      matches_written(buf, 1, 1) && memory.reads == reads &&
	      !blk_read_cached(&memory.dev, 2, 1, buf) &&
	      matches(buf, 2, 1) && memory.reads == reads + 1,
	      "partial multi-sector failure keeps earlier write and invalidates failed slot");
}

static void check_readonly_device(struct block_device *dev)
{
	u8 buf[BLK_SECTOR_SIZE];
	u8 src[BLK_SECTOR_SIZE];

	check(dev && dev != boot_disk && dev->read_only,
	      "negotiate VIRTIO_BLK_F_RO on read-only disk");
	if (!dev || !dev->read_only)
		return;
	check_read_device(dev, FIXTURE_SECTORS);

	fill_written(src, WRITE_SECTOR, 1);
	check(!blk_read_cached(dev, WRITE_SECTOR, 1, buf) &&
	      matches(buf, WRITE_SECTOR, 1) &&
	      blk_write(dev, WRITE_SECTOR, 1, src) == -EROFS &&
	      blk_write(dev, dev->sectors, 0, NULL) == -EROFS &&
	      blk_write(dev, dev->sectors, 1, src) == -EINVAL &&
	      !blk_read_cached(dev, WRITE_SECTOR, 1, buf) &&
	      matches(buf, WRITE_SECTOR, 1) &&
	      !blk_read(dev, WRITE_SECTOR, 1, buf) &&
	      matches(buf, WRITE_SECTOR, 1),
	      "reject writes to read-only virtio disk without altering data");
}

static void check_error_device(struct block_device *dev, const struct block_device *ro)
{
	u8 buf[2 * BLK_SECTOR_SIZE];
	u8 src[2 * BLK_SECTOR_SIZE];

	check(dev && dev != boot_disk && dev != ro && !dev->read_only &&
	      dev->sectors == FIXTURE_SECTORS,
	      "probe writable fault-injected virtio disk");
	if (!dev || dev->read_only || dev->sectors != FIXTURE_SECTORS)
		return;

	fill_written(src, ERR_SECTOR, 1);
	check(!blk_read_cached(dev, ERR_SECTOR, 1, buf) &&
	      matches(buf, ERR_SECTOR, 1) &&
	      blk_write(dev, ERR_SECTOR, 1, src) == -EIO &&
	      !blk_read_cached(dev, ERR_SECTOR, 1, buf) &&
	      matches(buf, ERR_SECTOR, 1) &&
	      !blk_read(dev, ERR_SECTOR, 1, buf) &&
	      matches(buf, ERR_SECTOR, 1),
	      "virtio write I/O error drops cached copy and preserves sector");

	fill_written(src, ERR_SECTOR - 1, 2);
	check(!blk_read_cached(dev, ERR_SECTOR - 1, 2, buf) &&
	      matches(buf, ERR_SECTOR - 1, 2) &&
	      blk_write(dev, ERR_SECTOR - 1, 2, src) == -EIO &&
	      !blk_read_cached(dev, ERR_SECTOR - 1, 1, buf) &&
	      matches_written(buf, ERR_SECTOR - 1, 1) &&
	      !blk_read(dev, ERR_SECTOR - 1, 1, buf) &&
	      matches_written(buf, ERR_SECTOR - 1, 1) &&
	      !blk_read_cached(dev, ERR_SECTOR, 1, buf) &&
	      matches(buf, ERR_SECTOR, 1),
	      "virtio multi-sector write stops on backend error after committing earlier sector");

	fill_written(src, ERR_SECTOR + 1, 1);
	check(!blk_write(dev, ERR_SECTOR + 1, 1, src) &&
	      !blk_read_cached(dev, ERR_SECTOR + 1, 1, buf) &&
	      matches_written(buf, ERR_SECTOR + 1, 1) &&
	      !blk_read(dev, ERR_SECTOR + 1, 1, buf) &&
	      matches_written(buf, ERR_SECTOR + 1, 1),
	      "virtio queue recovers to serve healthy writes after backend I/O error");
	check(blk_flush(dev) == -EIO, "report injected virtio flush failure after successful write");
	check(!blk_flush(dev), "virtio queue accepts another flush after I/O error");
}

void test_virtio_block(void)
{
	struct block_device *ro = arch_probe_test_disk(1);
	struct block_device *err_disk = arch_probe_test_disk(2);

	check(boot_disk && !boot_disk->read_only &&
	      arch_probe_test_disk(0) == boot_disk &&
	      !arch_probe_test_disk(3),
	      "boot disk is writable and test slot probing is bounded");
	check_read_device(boot_disk, FIXTURE_SECTORS);
	check_write_device(boot_disk);
	check(!blk_flush(boot_disk), "flush written sectors before shutdown");
	check_readonly_device(ro);
	check_error_device(err_disk, ro);
}

void test_block_readback(void)
{
	u8 buf[WRITE_COUNT * BLK_SECTOR_SIZE];

	check(boot_disk && boot_disk->sectors == FIXTURE_SECTORS &&
	      !blk_read(boot_disk, WRITE_SECTOR, WRITE_COUNT, buf) &&
	      matches_written(buf, WRITE_SECTOR, WRITE_COUNT),
	      "read flushed sectors from the previous boot");
	check(!blk_read(boot_disk, WRITE_SECTOR - 1, 1, buf) &&
	      matches(buf, WRITE_SECTOR - 1, 1) &&
	      !blk_read(boot_disk, WRITE_SECTOR + WRITE_COUNT, 1, buf) &&
	      matches(buf, WRITE_SECTOR + WRITE_COUNT, 1),
	      "neighboring sectors remain intact across boots");
}
