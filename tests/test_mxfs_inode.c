#include <minux/block.h>
#include <minux/buddy.h>
#include <minux/byteorder.h>
#include <minux/errno.h>
#include <minux/irq.h>
#include <minux/limits.h>
#include <minux/mxfs.h>
#include <minux/slab.h>
#include <minux/stat.h>
#include <minux/string.h>
#include <minux/task.h>
#include "test.h"

#define SECTORS      MXFS_SECTORS_PER_BLOCK
#define TEST_BLOCKS  32U
#define TEST_INODES  20U
#define TABLE_START  3U
#define DATA_START   5U
#define DATA_BLOCKS  (TEST_BLOCKS - DATA_START)

/*
 * 32 块内存镜像：0 为超级块，1 为块位图，2 为 inode 位图，
 * 3..4 为 inode 表（覆盖 1..16 与 17..20 跨块边界），5..31 为数据区。
 */
static struct {
	struct block_device dev;
	u8 blocks[TEST_BLOCKS][MXFS_BLOCK_SIZE];
	unsigned int reads, writes, flushes;
	unsigned int fail_read, fail_write, fail_flush;
	u64 fail_read_block;
} idisk;

static u8 *inode_slot(u64 ino)
{
	u64 idx = ino - 1;

	return idisk.blocks[TABLE_START + idx / MXFS_INODES_PER_BLOCK] +
	       (idx % MXFS_INODES_PER_BLOCK) * MXFS_INODE_SIZE;
}

static int idisk_read(struct block_device *dev, u64 sector, void *buf)
{
	u64 block = sector / SECTORS;
	unsigned int off = (sector % SECTORS) * BLK_SECTOR_SIZE;

	(void)dev;
	idisk.reads++;
	if (block >= TEST_BLOCKS)
		return -EIO;
	if (idisk.fail_read && idisk.reads == idisk.fail_read)
		return -EIO;
	if (idisk.fail_read_block && block == idisk.fail_read_block)
		return -EIO;
	memcpy(buf, idisk.blocks[block] + off, BLK_SECTOR_SIZE);
	return 0;
}

static int idisk_write(struct block_device *dev, u64 sector, const void *buf)
{
	u64 block = sector / SECTORS;
	unsigned int off = (sector % SECTORS) * BLK_SECTOR_SIZE;

	(void)dev;
	idisk.writes++;
	if (block >= TEST_BLOCKS)
		return -EIO;
	if (idisk.fail_write && idisk.writes == idisk.fail_write)
		return -EIO;
	memcpy(idisk.blocks[block] + off, buf, BLK_SECTOR_SIZE);
	return 0;
}

static int idisk_flush(struct block_device *dev)
{
	(void)dev;
	idisk.flushes++;
	if (idisk.fail_flush && idisk.flushes == idisk.fail_flush)
		return -ETIMEDOUT;
	return 0;
}

static void put32(u8 *p, u32 v)
{
	u32 raw = cpu_to_le32(v);

	memcpy(p, &raw, sizeof(raw));
}

static void put64(u8 *p, u64 v)
{
	u64 raw = cpu_to_le64(v);

	memcpy(p, &raw, sizeof(raw));
}

static u16 get16(const u8 *p)
{
	u16 raw;

	memcpy(&raw, p, sizeof(raw));
	return le16_to_cpu(raw);
}

static u32 get32(const u8 *p)
{
	u32 raw;

	memcpy(&raw, p, sizeof(raw));
	return le32_to_cpu(raw);
}

static u64 get64(const u8 *p)
{
	u64 raw;

	memcpy(&raw, p, sizeof(raw));
	return le64_to_cpu(raw);
}

static void set_bitmap_range(u8 *block, unsigned int count, unsigned int used)
{
	memset(block, 0, MXFS_BLOCK_SIZE);
	for (unsigned int bit = 0; bit < MXFS_BITS_PER_BLOCK; bit++)
		if (bit < used || bit >= count)
			block[bit / 8] |= 1U << (bit % 8);
}

static void format_idisk(void)
{
	struct mxfs_disk_inode root;

	memset(&idisk, 0, sizeof(idisk));
	idisk.dev.sectors = TEST_BLOCKS * SECTORS;
	idisk.dev.read_sector = idisk_read;
	idisk.dev.write_sector = idisk_write;
	idisk.dev.flush = idisk_flush;

	put32(idisk.blocks[0] + MXFS_SB_MAGIC, MXFS_MAGIC);
	put32(idisk.blocks[0] + MXFS_SB_VERSION, MXFS_VERSION);
	put32(idisk.blocks[0] + MXFS_SB_BLOCK_SIZE, MXFS_BLOCK_SIZE);
	put32(idisk.blocks[0] + MXFS_SB_INODE_SIZE, MXFS_INODE_SIZE);
	put64(idisk.blocks[0] + MXFS_SB_BLOCK_COUNT, TEST_BLOCKS);
	put64(idisk.blocks[0] + MXFS_SB_INODE_COUNT, TEST_INODES);
	put64(idisk.blocks[0] + MXFS_SB_BLOCK_BITMAP_START, 1);
	put64(idisk.blocks[0] + MXFS_SB_INODE_BITMAP_START, 2);
	put64(idisk.blocks[0] + MXFS_SB_INODE_TABLE_START, TABLE_START);
	put64(idisk.blocks[0] + MXFS_SB_DATA_START, DATA_START);
	put64(idisk.blocks[0] + MXFS_SB_ROOT_INO, MXFS_ROOT_INO);

	set_bitmap_range(idisk.blocks[1], TEST_BLOCKS, DATA_START);
	set_bitmap_range(idisk.blocks[2], TEST_INODES, 1);

	mxfs_inode_init(&root, MXFS_ROOT_MODE);
	mxfs_inode_encode(inode_slot(MXFS_ROOT_INO), &root);
}

static bool space_eq(struct mxfs *fs, u64 free_blocks, u64 free_inodes)
{
	struct mxfs_space sp;

	return !mxfs_get_space(fs, &sp) &&
	       sp.free_blocks == free_blocks && sp.free_inodes == free_inodes;
}

static bool slot_is_zero(const u8 *slot)
{
	for (size_t i = 0; i < MXFS_INODE_SIZE; i++)
		if (slot[i])
			return false;
	return true;
}

static void test_format_and_codecs(void)
{
	struct mxfs_layout layout, bad_layout;
	struct mxfs_disk_inode src, dst;
	u8 raw[MXFS_INODE_SIZE];
	unsigned int off = 999;
	u64 blk = 999;

	check(mxfs_compute_layout(TEST_BLOCKS, TEST_INODES, &layout) &&
	      layout.inode_table_start == TABLE_START && layout.data_start == DATA_START,
	      "compute 32-block test layout with 2 inode table blocks");

	check(mxfs_inode_loc(&layout, 1, &blk, &off) && blk == 3 && off == 0 &&
	      mxfs_inode_loc(&layout, 16, &blk, &off) && blk == 3 && off == 3840 &&
	      mxfs_inode_loc(&layout, 17, &blk, &off) && blk == 4 && off == 0 &&
	      mxfs_inode_loc(&layout, 20, &blk, &off) && blk == 4 && off == 768,
	      "locate inodes across block boundary");

	bad_layout = layout;
	bad_layout.inode_table_start = ULLONG_MAX - 1;
	bad_layout.data_start = ULLONG_MAX;
	bad_layout.block_count = ULLONG_MAX;
	bad_layout.inode_count = 32;
	check(!mxfs_inode_loc(&layout, 0, &blk, &off) &&
	      !mxfs_inode_loc(&layout, 21, &blk, &off) &&
	      !mxfs_inode_loc(&layout, ULLONG_MAX, &blk, &off) &&
	      !mxfs_inode_loc(NULL, 1, &blk, &off) &&
	      !mxfs_inode_loc(&layout, 1, NULL, &off) &&
	      !mxfs_inode_loc(&layout, 1, &blk, NULL) &&
	      !mxfs_inode_loc(&bad_layout, 17, &blk, &off),
	      "reject out-of-range and overflowed inode locations");

	format_idisk();
	const u8 *root_raw = inode_slot(MXFS_ROOT_INO);
	bool unalloc_zero = true, empty_ext_zero = true;

	for (u64 ino = 2; ino <= TEST_INODES; ino++)
		unalloc_zero &= slot_is_zero(inode_slot(ino));
	for (size_t i = MXFS_INO_EXTENT_ROOT + MXFS_EXTENT_HEADER_SIZE; i < MXFS_INODE_SIZE; i++)
		empty_ext_zero &= !root_raw[i];
	check(get32(root_raw + MXFS_INO_MODE) == (S_IFDIR | 0755) &&
	      get32(root_raw + MXFS_INO_NLINK) == 2 &&
	      get32(root_raw + MXFS_INO_UID) == 0 &&
	      get32(root_raw + MXFS_INO_GID) == 0 &&
	      get64(root_raw + MXFS_INO_SIZE) == 0 &&
	      get64(root_raw + MXFS_INO_BLOCKS) == 0 &&
	      get32(root_raw + MXFS_INO_EXTENT_ROOT + MXFS_EH_MAGIC) == MXFS_EXTENT_MAGIC &&
	      get16(root_raw + MXFS_INO_EXTENT_ROOT + MXFS_EH_ENTRIES) == 0 &&
	      get16(root_raw + MXFS_INO_EXTENT_ROOT + MXFS_EH_DEPTH) == 0 &&
	      empty_ext_zero && unalloc_zero,
	      "formatted root inode and unallocated slots match exact byte spec");

	memset(&src, 0, sizeof(src));
	src.mode = S_IFREG | 0751;
	src.nlink = 4;
	src.uid = 0x12345678U;
	src.gid = 0x9abcdef0U;
	src.size = 0x0102030405060708ULL;
	src.blocks = 5;
	src.atime = (struct mxfs_timestamp){ .sec = -123456789LL, .nsec = 999999999U };
	src.mtime = (struct mxfs_timestamp){ .sec = 1735689600LL, .nsec = 12345678U };
	src.ctime = (struct mxfs_timestamp){ .sec = 1735689601LL, .nsec = 87654321U };
	src.btime = (struct mxfs_timestamp){ .sec = 1700000000LL, .nsec = 42U };
	src.flags = 0xaabbccddU;
	src.generation = 0x13579bdfU;
	for (unsigned int i = 0; i < MXFS_INO_RESERVED_LEN; i++)
		src.reserved[i] = (u8)(0x40 + i);
	mxfs_extent_root_init(&src.extent_root);
	src.extent_root.header.entries = 2;
	src.extent_root.extents[0] = (struct mxfs_extent){
		.logical_start = 0, .length = 2, .physical_start = 6
	};
	src.extent_root.extents[1] = (struct mxfs_extent){
		.logical_start = 5, .length = 3, .physical_start = 10
	};

	mxfs_inode_encode(raw, &src);
	check(get32(raw + 0) == src.mode &&
	      get32(raw + 4) == src.nlink &&
	      get32(raw + 8) == src.uid &&
	      get32(raw + 12) == src.gid &&
	      get64(raw + 16) == src.size &&
	      get64(raw + 24) == src.blocks &&
	      (s64)get64(raw + 32) == src.atime.sec &&
	      get32(raw + 40) == src.atime.nsec &&
	      get32(raw + 44) == 0 &&
	      (s64)get64(raw + 48) == src.mtime.sec &&
	      get32(raw + 56) == src.mtime.nsec &&
	      (s64)get64(raw + 64) == src.ctime.sec &&
	      (s64)get64(raw + 80) == src.btime.sec &&
	      get32(raw + 96) == src.flags &&
	      get32(raw + 100) == src.generation &&
	      raw[104] == 0x40 && raw[127] == 0x40 + 23 &&
	      get32(raw + 128) == MXFS_EXTENT_MAGIC &&
	      get16(raw + 132) == 2 && get16(raw + 134) == 0 &&
	      get32(raw + 144) == 0 && get32(raw + 148) == 2 && get64(raw + 152) == 6 &&
	      get32(raw + 160) == 5 && get32(raw + 164) == 3 && get64(raw + 168) == 10,
	      "encode every inode and extent field at fixed little-endian offsets");

	mxfs_inode_decode(raw, &dst);
	check(!mxfs_inode_validate(&dst, &layout) && !memcmp(&src, &dst, sizeof(src)),
	      "round-trip decode depth-0 inode and extents");

	/* 验证 depth = 1 根索引与 4096 B 外部叶子节点编解码（不在栈上分配 4 KiB）。 */
	mxfs_extent_root_init(&src.extent_root);
	src.extent_root.header.depth = 1;
	src.extent_root.header.entries = 2;
	src.extent_root.indexes[0] = (struct mxfs_extent_index){ .logical_start = 0, .child_block = 7 };
	src.extent_root.indexes[1] = (struct mxfs_extent_index){ .logical_start = 128, .child_block = 9 };
	src.blocks = 12;
	mxfs_inode_encode(raw, &src);
	mxfs_inode_decode(raw, &dst);
	check(!mxfs_inode_validate(&dst, &layout) &&
	      get16(raw + 134) == 1 && get32(raw + 160) == 128 && get64(raw + 168) == 9 &&
	      dst.extent_root.indexes[1].logical_start == 128 &&
	      dst.extent_root.indexes[1].child_block == 9,
	      "round-trip decode depth-1 extent index root");

	struct mxfs_extent_node *node_in = kmalloc(sizeof(*node_in));
	struct mxfs_extent_node *node_out = kmalloc(sizeof(*node_out));
	u8 *node_buf = kmalloc(MXFS_BLOCK_SIZE);
	struct mxfs_layout wide_layout;

	check(node_in && node_out && node_buf &&
	      mxfs_compute_layout(4096, 64, &wide_layout), "allocate external extent node buffers");
	if (node_in && node_out && node_buf) {
		mxfs_extent_node_init(node_in);
		node_in->header.entries = MXFS_EXTENT_NODE_MAX;
		for (u16 i = 0; i < MXFS_EXTENT_NODE_MAX; i++) {
			node_in->extents[i] = (struct mxfs_extent){
				.logical_start = (u32)i * 2U,
				.length = 1,
				.physical_start = wide_layout.data_start + i,
			};
		}
		mxfs_extent_node_encode(node_buf, node_in);
		mxfs_extent_node_decode(node_buf, node_out);
		check(!mxfs_extent_node_validate(node_out, &wide_layout) &&
		      get16(node_buf + MXFS_EH_ENTRIES) == 255 &&
		      node_out->extents[254].logical_start == 508 &&
		      node_out->extents[254].physical_start == wide_layout.data_start + 254,
		      "encode, decode and validate full 255-entry external leaf node");
		node_out->header.depth = 1;
		check(mxfs_extent_node_validate(node_out, &wide_layout) == -EINVAL,
		      "external extent node cannot exceed depth 0");
		node_out->header.depth = 0;
		node_out->header.entries = 256;
		check(mxfs_extent_node_validate(node_out, &wide_layout) == -EINVAL,
		      "external extent node rejects entries > 255");
	}
	kfree(node_buf);
	kfree(node_out);
	kfree(node_in);
}

static void test_lifecycle_and_rmw(void)
{
	struct mxfs_disk_inode info, updated;
	struct mxfs *fs;
	u8 (*snap3)[MXFS_BLOCK_SIZE] = kmalloc(MXFS_BLOCK_SIZE);
	u8 (*snap4)[MXFS_BLOCK_SIZE] = kmalloc(MXFS_BLOCK_SIZE);
	u64 ino = 0;

	check(snap3 && snap4, "allocate RMW snapshot pages");
	if (!snap3 || !snap4)
		goto out_free;

	format_idisk();
	check(!mxfs_probe(&idisk.dev) && !mxfs_init(&idisk.dev, &fs) &&
	      space_eq(fs, DATA_BLOCKS, TEST_INODES - 1),
	      "probe and initialize formatted v6.5 disk");

	check(!mxfs_inode_read(fs, MXFS_ROOT_INO, &info) &&
	      info.mode == (S_IFDIR | 0755) && info.nlink == 2 &&
	      info.extent_root.header.magic == MXFS_EXTENT_MAGIC &&
	      info.extent_root.header.entries == 0 && info.extent_root.header.depth == 0,
	      "read root inode 1 metadata");

	bool created_all = true;
	for (u64 expected = 2; expected <= TEST_INODES; expected++) {
		u32 mode = (expected % 4 == 0) ? (S_IFDIR | 0750) : (S_IFREG | 0644);
		struct mxfs_disk_inode created;

		if (mxfs_inode_create(fs, mode, &ino, &created) || ino != expected ||
		    created.mode != mode || created.nlink != (S_ISDIR(mode) ? 2U : 1U) ||
		    mxfs_inode_read(fs, expected, &info) || memcmp(&created, &info, sizeof(info)))
			created_all = false;
	}
	check(created_all && space_eq(fs, DATA_BLOCKS, 0),
	      "create files and directories across inode 16/17 block boundary");
	check(mxfs_inode_create(fs, S_IFREG | 0644, &ino, NULL) == -ENOSPC && !ino,
	      "return -ENOSPC when inode table is full");

	/* 修改块 3 末尾的 inode 16，验证同块 1..15 和跨块 17..20 逐字节保持不变。 */
	memcpy(*snap3, idisk.blocks[3], MXFS_BLOCK_SIZE);
	memcpy(*snap4, idisk.blocks[4], MXFS_BLOCK_SIZE);
	check(!mxfs_inode_read(fs, 16, &updated), "read inode 16 before RMW");
	updated.mode = S_IFDIR | 0700;	/* inode 16 原为目录 (16 % 4 == 0) */
	updated.nlink = 5;
	updated.uid = 1000;
	updated.gid = 1000;
	updated.size = 4096ULL * 100;
	updated.mtime = (struct mxfs_timestamp){ .sec = 1735600000LL, .nsec = 500000U };
	updated.flags = 0x55aaU;
	updated.generation = 9;
	updated.reserved[0] = 0xde;
	updated.reserved[23] = 0xad;
	check(!mxfs_inode_write(fs, 16, &updated) &&
	      !memcmp(*snap3, idisk.blocks[3], 15 * MXFS_INODE_SIZE) &&
	      !memcmp(*snap4, idisk.blocks[4], MXFS_BLOCK_SIZE) &&
	      !mxfs_inode_read(fs, 16, &info) && !memcmp(&updated, &info, sizeof(info)),
	      "RMW updates target 256-byte slot without disturbing sibling or adjacent blocks");

	/* 再次只改 size，验证 reserved、flags、generation 与时间戳均被保留。 */
	info.size = 8192;
	check(!mxfs_inode_write(fs, 16, &info) && !mxfs_inode_read(fs, 16, &updated) &&
	      updated.size == 8192 && updated.uid == 1000 && updated.flags == 0x55aaU &&
	      updated.generation == 9 && updated.reserved[0] == 0xde &&
	      updated.reserved[23] == 0xad && updated.mtime.sec == 1735600000LL,
	      "preserve untouched and reserved fields across subsequent updates");

	/* 回收跨块边界的 inode 2、16、17，验证磁盘清零与编号复用。 */
	check(!mxfs_inode_delete(fs, 2) && !mxfs_inode_delete(fs, 16) &&
	      !mxfs_inode_delete(fs, 17) && space_eq(fs, DATA_BLOCKS, 3) &&
	      slot_is_zero(inode_slot(2)) && slot_is_zero(inode_slot(16)) &&
	      slot_is_zero(inode_slot(17)) &&
	      mxfs_inode_read(fs, 2, &info) == -ENOENT &&
	      mxfs_inode_read(fs, 16, &info) == -ENOENT &&
	      mxfs_inode_read(fs, 17, &info) == -ENOENT,
	      "delete zeroes target 256-byte slots and marks inodes unallocated");

	u64 r1 = 0, r2 = 0, r3 = 0;
	check(!mxfs_inode_create(fs, S_IFREG | 0600, &r1, &info) && r1 == 2 &&
	      info.uid == 0 && info.flags == 0 && info.reserved[0] == 0 &&
	      !mxfs_inode_create(fs, S_IFREG | 0644, &r2, &info) && r2 == 16 &&
	      info.mode == (S_IFREG | 0644) && info.nlink == 1 && info.reserved[23] == 0 &&
	      !mxfs_inode_create(fs, S_IFDIR | 0755, &r3, &info) && r3 == 17 &&
	      space_eq(fs, DATA_BLOCKS, 0),
	      "reallocate deleted inode numbers with clean metadata");

	mxfs_destroy(fs);
out_free:
	kfree(snap4);
	kfree(snap3);
}

static void expect_corrupt(struct mxfs *fs, const struct mxfs_disk_inode *corrupt, const char *what)
{
	struct mxfs_disk_inode out, sentinel;

	memset(&sentinel, 0x7e, sizeof(sentinel));
	out = sentinel;
	mxfs_inode_encode(inode_slot(2), corrupt);
	check(mxfs_inode_read(fs, 2, &out) == -EINVAL &&
	      !memcmp(&out, &sentinel, sizeof(out)), what);
}

static void test_validation_and_errors(void)
{
	struct mxfs_disk_inode good, bad;
	struct mxfs *fs;
	u64 ino = 77;

	/* 旧镜像（全零根 inode）必须在探测与初始化时均被拒绝。 */
	format_idisk();
	memset(inode_slot(MXFS_ROOT_INO), 0, MXFS_INODE_SIZE);
	check(mxfs_probe(&idisk.dev) == -EINVAL && mxfs_init(&idisk.dev, &fs) == -EINVAL && !fs,
	      "reject pre-v6.5 image with uninitialized root inode");

	format_idisk();
	put32(inode_slot(MXFS_ROOT_INO) + MXFS_INO_MODE, S_IFREG | 0644);
	check(mxfs_probe(&idisk.dev) == -EINVAL && mxfs_init(&idisk.dev, &fs) == -EINVAL && !fs,
	      "reject non-directory root inode");

	format_idisk();
	check(!mxfs_init(&idisk.dev, &fs), "initialize validation test fs");
	check(!mxfs_inode_create(fs, S_IFREG | 0644, &ino, &good) && ino == 2,
	      "create baseline regular inode");

	unsigned int writes = idisk.writes;
	check(mxfs_inode_create(NULL, S_IFREG | 0644, &ino, NULL) == -EINVAL && !ino &&
	      mxfs_inode_create(fs, S_IFREG | 0644, NULL, NULL) == -EINVAL &&
	      mxfs_inode_create(fs, 0, &ino, NULL) == -EINVAL && !ino &&
	      mxfs_inode_create(fs, S_IFIFO | 0644, &ino, NULL) == -EINVAL && !ino &&
	      mxfs_inode_create(fs, S_IFCHR | 0600, &ino, NULL) == -EINVAL && !ino &&
	      mxfs_inode_create(fs, S_IFREG | 0200000U, &ino, NULL) == -EINVAL && !ino &&
	      mxfs_inode_read(NULL, 1, &bad) == -EINVAL &&
	      mxfs_inode_read(fs, 1, NULL) == -EINVAL &&
	      mxfs_inode_read(fs, 0, &bad) == -EINVAL &&
	      mxfs_inode_read(fs, TEST_INODES + 1, &bad) == -EINVAL &&
	      mxfs_inode_read(fs, ULLONG_MAX, &bad) == -EINVAL &&
	      mxfs_inode_read(fs, 3, &bad) == -ENOENT &&
	      mxfs_inode_write(fs, 3, &good) == -ENOENT &&
	      mxfs_inode_write(fs, 0, &good) == -EINVAL &&
	      mxfs_inode_write(fs, TEST_INODES + 1, &good) == -EINVAL &&
	      mxfs_inode_delete(fs, 0) == -EINVAL &&
	      mxfs_inode_delete(fs, MXFS_ROOT_INO) == -EINVAL &&
	      mxfs_inode_delete(fs, 3) == -EINVAL &&
	      mxfs_inode_delete(fs, TEST_INODES + 1) == -EINVAL &&
	      idisk.writes == writes,
	      "reject invalid arguments, unallocated reads/writes, double free and root delete without I/O");

	bad = good;
	bad.mode = S_IFDIR | 0755;
	check(mxfs_inode_write(fs, 2, &bad) == -EINVAL, "forbid changing existing inode file type");

	struct mxfs_disk_inode root_bad;
	check(!mxfs_inode_read(fs, MXFS_ROOT_INO, &root_bad), "read root inode");
	root_bad.nlink = 1;
	check(mxfs_inode_write(fs, MXFS_ROOT_INO, &root_bad) == -EINVAL,
	      "forbid dropping root directory nlink below 2");

	/* 仍含数据块或有效映射的 inode 禁止在 v6.5 直接回收；写入映射前先通过分配器分配物理块。 */
	u64 blk0 = 0, blk1 = 0;
	bad = good;
	check(!mxfs_alloc_block(fs, &blk0) && !mxfs_alloc_block(fs, &blk1) &&
	      blk0 == DATA_START && blk1 == DATA_START + 1,
	      "allocate real data blocks before attaching test extent");
	bad.blocks = 2;
	bad.extent_root.header.entries = 1;
	bad.extent_root.extents[0] = (struct mxfs_extent){
		.logical_start = 0, .length = 2, .physical_start = blk0
	};
	check(!mxfs_inode_write(fs, 2, &bad) && mxfs_inode_delete(fs, 2) == -EBUSY &&
	      !mxfs_inode_write(fs, 2, &good) &&
	      !mxfs_free_block(fs, blk0) && !mxfs_free_block(fs, blk1) &&
	      space_eq(fs, DATA_BLOCKS, TEST_INODES - 2),
	      "refuse deleting inode that still has extent mappings or blocks");

	/* 逐项注入盘上损坏并确认 mxfs_inode_read 拒绝发布且不污染输出缓冲区。 */
	bad = good; bad.mode = S_IFLNK | 0777;
	expect_corrupt(fs, &bad, "reject unsupported symlink mode on disk");

	bad = good; bad.atime.nsec = MXFS_NSEC_MAX;
	expect_corrupt(fs, &bad, "reject timestamp nsec >= 1e9");

	bad = good; bad.mtime.reserved = 1;
	expect_corrupt(fs, &bad, "reject non-zero timestamp reserved field");

	bad = good; bad.extent_root.header.magic = MXFS_MAGIC;
	expect_corrupt(fs, &bad, "reject wrong extent magic");

	bad = good; bad.extent_root.header.depth = 2;
	expect_corrupt(fs, &bad, "reject extent depth > 1");

	bad = good; bad.extent_root.header.entries = 8;
	expect_corrupt(fs, &bad, "reject root entries > 7");

	bad = good; bad.extent_root.header.flags = 1;
	expect_corrupt(fs, &bad, "reject unknown extent header flags");

	bad = good; bad.extent_root.header.reserved = 1;
	expect_corrupt(fs, &bad, "reject non-zero extent header reserved");

	bad = good; bad.extent_root.header.depth = 1;
	expect_corrupt(fs, &bad, "reject empty depth-1 extent tree");

	bad = good; bad.blocks = 1;
	expect_corrupt(fs, &bad, "reject non-zero blocks on empty depth-0 tree");

	bad = good;
	bad.extent_root.header.entries = 1;
	bad.extent_root.extents[0] = (struct mxfs_extent){ 0, 0, DATA_START };
	expect_corrupt(fs, &bad, "reject zero-length extent");

	bad = good;
	bad.blocks = 4;
	bad.extent_root.header.entries = 1;
	bad.extent_root.extents[0] = (struct mxfs_extent){ UINT_MAX - 2, 4, DATA_START };
	expect_corrupt(fs, &bad, "reject logical extent overflow");

	bad = good;
	bad.blocks = 3;
	bad.extent_root.header.entries = 2;
	bad.extent_root.extents[0] = (struct mxfs_extent){ 4, 2, DATA_START };
	bad.extent_root.extents[1] = (struct mxfs_extent){ 5, 1, DATA_START + 2 };
	expect_corrupt(fs, &bad, "reject overlapping extents");

	bad = good;
	bad.blocks = 2;
	bad.extent_root.header.entries = 2;
	bad.extent_root.extents[0] = (struct mxfs_extent){ 5, 1, DATA_START };
	bad.extent_root.extents[1] = (struct mxfs_extent){ 2, 1, DATA_START + 1 };
	expect_corrupt(fs, &bad, "reject out-of-order extents");

	bad = good;
	bad.blocks = 1;
	bad.extent_root.header.entries = 1;
	bad.extent_root.extents[0] = (struct mxfs_extent){ 0, 1, DATA_START - 1 };
	expect_corrupt(fs, &bad, "reject extent pointing into metadata blocks");

	bad = good;
	bad.blocks = 3;
	bad.extent_root.header.entries = 1;
	bad.extent_root.extents[0] = (struct mxfs_extent){ 0, 3, TEST_BLOCKS - 2 };
	expect_corrupt(fs, &bad, "reject extent past end of disk");

	bad = good;
	bad.blocks = 4;
	bad.extent_root.header.depth = 1;
	bad.extent_root.header.entries = 2;
	bad.extent_root.indexes[0] = (struct mxfs_extent_index){ 10, 0, DATA_START };
	bad.extent_root.indexes[1] = (struct mxfs_extent_index){ 10, 0, DATA_START + 1 };
	expect_corrupt(fs, &bad, "reject non-increasing extent index logical_start");

	bad = good;
	bad.blocks = 4;
	bad.extent_root.header.depth = 1;
	bad.extent_root.header.entries = 2;
	bad.extent_root.indexes[0] = (struct mxfs_extent_index){ 0, 0, DATA_START };
	bad.extent_root.indexes[1] = (struct mxfs_extent_index){ 10, 0, DATA_START };
	expect_corrupt(fs, &bad, "reject duplicate child_block in extent index");

	bad = good;
	bad.blocks = 2;
	bad.extent_root.header.depth = 1;
	bad.extent_root.header.entries = 1;
	bad.extent_root.indexes[0] = (struct mxfs_extent_index){ 0, 0, DATA_START - 1 };
	expect_corrupt(fs, &bad, "reject extent index child_block outside data area");

	mxfs_inode_encode(inode_slot(2), &good);
	check(!mxfs_inode_delete(fs, 2) && mxfs_inode_delete(fs, 2) == -EINVAL,
	      "restore valid inode, delete once and reject second delete");
	mxfs_destroy(fs);
}

static void assert_frozen(struct mxfs *fs)
{
	struct mxfs_disk_inode tmp;
	struct mxfs_space sp;
	unsigned int writes = idisk.writes;
	u64 ino = 99;

	mxfs_inode_init(&tmp, MXFS_ROOT_MODE);
	check(mxfs_inode_create(fs, S_IFREG | 0644, &ino, NULL) == -EIO && !ino &&
	      mxfs_inode_read(fs, MXFS_ROOT_INO, &tmp) == -EIO &&
	      mxfs_inode_write(fs, MXFS_ROOT_INO, &tmp) == -EIO &&
	      mxfs_inode_delete(fs, 2) == -EIO &&
	      mxfs_get_space(fs, &sp) == -EIO &&
	      idisk.writes == writes,
	      "freeze filesystem instance after uncertain write or flush failure");
}

static void test_fault_injection(void)
{
	struct mxfs_disk_inode info;
	struct mxfs *fs;
	u64 ino = 99;

	/* 1. create 在分配位图后读取 inode 表块失败：磁盘未写过该槽位，应回滚位图并保持实例可用。 */
	format_idisk();
	check(!mxfs_init(&idisk.dev, &fs), "init fs for create read-rollback");
	idisk.fail_read_block = TABLE_START;
	check(mxfs_inode_create(fs, S_IFREG | 0644, &ino, NULL) == -EIO && !ino &&
	      space_eq(fs, DATA_BLOCKS, TEST_INODES - 1),
	      "roll back allocated inode bit when reading inode block fails");
	idisk.fail_read_block = 0;
	/* Next Fit 释放时不回退游标，因此下一次分配拿到 3，而回滚的 2 仍保持未分配并可在回绕时复用。 */
	check(mxfs_inode_read(fs, 2, &info) == -ENOENT &&
	      !mxfs_inode_create(fs, S_IFREG | 0644, &ino, &info) && ino == 3 &&
	      space_eq(fs, DATA_BLOCKS, TEST_INODES - 2),
	      "keep rolled-back inode 2 free while Next Fit advances cleanly");

	/* 2. read / write / delete 的读取阶段失败：传播 -EIO，不进入冻结态。 */
	idisk.fail_read = idisk.reads + 1;
	check(mxfs_inode_read(fs, ino, &info) == -EIO, "propagate read error from mxfs_inode_read");
	idisk.fail_read = idisk.reads + 1;
	check(mxfs_inode_write(fs, ino, &info) == -EIO, "propagate read error from mxfs_inode_write");
	idisk.fail_read = idisk.reads + 1;
	check(mxfs_inode_delete(fs, ino) == -EIO, "propagate read error from mxfs_inode_delete");
	idisk.fail_read = 0;
	check(!mxfs_inode_read(fs, ino, &info), "fs remains usable after pure read errors");
	mxfs_destroy(fs);

	/* 3. create 写入 inode 表块中途失败：进入错误冻结态。 */
	format_idisk();
	check(!mxfs_init(&idisk.dev, &fs), "init fs for create write failure");
	idisk.fail_write = idisk.writes + SECTORS + 3;	/* 跳过位图块 8 扇区，在 inode 表块第 3 扇区失败 */
	check(mxfs_inode_create(fs, S_IFREG | 0644, &ino, NULL) == -EIO && !ino,
	      "propagate mid-block write failure during create");
	idisk.fail_write = 0;
	assert_frozen(fs);
	mxfs_destroy(fs);

	/* 4. write Flush 失败：传播 -ETIMEDOUT 并冻结。 */
	format_idisk();
	check(!mxfs_init(&idisk.dev, &fs) &&
	      !mxfs_inode_create(fs, S_IFREG | 0644, &ino, &info), "prepare inode for flush failure");
	info.size = 1234;
	idisk.fail_flush = idisk.flushes + 1;
	check(mxfs_inode_write(fs, ino, &info) == -ETIMEDOUT,
	      "propagate flush failure during mxfs_inode_write");
	idisk.fail_flush = 0;
	assert_frozen(fs);
	mxfs_destroy(fs);

	/* 5. delete 清零写入失败：不继续释放位图，直接冻结。 */
	format_idisk();
	check(!mxfs_init(&idisk.dev, &fs) &&
	      !mxfs_inode_create(fs, S_IFREG | 0644, &ino, &info), "prepare inode for delete failure");
	idisk.fail_write = idisk.writes + 2;
	check(mxfs_inode_delete(fs, ino) == -EIO,
	      "propagate write failure during mxfs_inode_delete");
	idisk.fail_write = 0;
	assert_frozen(fs);
	mxfs_destroy(fs);
}

/* 3 个任务并发修改同一个 4 KiB 块（块 3）内的不同 inode（2..13）。 */
struct same_block_ctx {
	struct mxfs *fs;
	unsigned int next_id;
	bool failed;
};

static void same_block_worker(void *arg)
{
	struct same_block_ctx *ctx = arg;
	unsigned long flags = arch_local_irq_save();
	unsigned int wid = ctx->next_id++;

	arch_local_irq_restore(flags);

	for (unsigned int round = 1; round <= 20; round++) {
		for (unsigned int slot = 0; slot < 4; slot++) {
			u64 ino = 2 + wid * 4 + slot;
			struct mxfs_disk_inode cur;

			if (mxfs_inode_read(ctx->fs, ino, &cur))
				goto fail;
			if (cur.uid != wid + 1 || cur.generation != round - 1)
				goto fail;
			cur.size = (u64)ino * 1024ULL + round;
			cur.generation = round;
			cur.mtime.sec = (s64)(1000 + round);
			schedule();
			if (mxfs_inode_write(ctx->fs, ino, &cur))
				goto fail;
		}
	}
	return;
fail:
	ctx->failed = true;
}

/* 3 个任务并发创建、修改、查询空间并回收 inode。 */
struct churn_ctx {
	struct mxfs *fs;
	bool active[TEST_INODES + 1];
	bool failed;
};

static void churn_worker(void *arg)
{
	struct churn_ctx *ctx = arg;

	for (unsigned int i = 0; i < 20; i++) {
		u32 mode = (i & 1) ? (S_IFDIR | 0755) : (S_IFREG | 0640);
		struct mxfs_disk_inode node, verify;
		struct mxfs_space sp;
		u64 ino = 0;

		if (mxfs_inode_create(ctx->fs, mode, &ino, &node) ||
		    ino <= MXFS_ROOT_INO || ino > TEST_INODES)
			goto fail;

		unsigned long flags = arch_local_irq_save();
		if (ctx->active[ino])
			ctx->failed = true;
		ctx->active[ino] = true;
		arch_local_irq_restore(flags);

		node.size = ino * 4096ULL + i;
		node.flags = (u32)(0x1000U + i);
		if (mxfs_inode_write(ctx->fs, ino, &node))
			goto fail;
		schedule();
		if (mxfs_get_space(ctx->fs, &sp) || mxfs_inode_read(ctx->fs, ino, &verify) ||
		    verify.mode != mode || verify.size != node.size || verify.flags != node.flags)
			goto fail;

		flags = arch_local_irq_save();
		ctx->active[ino] = false;
		arch_local_irq_restore(flags);

		if (mxfs_inode_delete(ctx->fs, ino))
			goto fail;

		/* 同时穿插底层位图公开接口调用，验证单把 fs->lock 下与对象操作无死锁与竞争。 */
		u64 raw_ino = 0;
		if (mxfs_alloc_inode(ctx->fs, &raw_ino) ||
		    raw_ino <= MXFS_ROOT_INO || raw_ino > TEST_INODES)
			goto fail;
		flags = arch_local_irq_save();
		if (ctx->active[raw_ino])
			ctx->failed = true;
		ctx->active[raw_ino] = true;
		arch_local_irq_restore(flags);
		schedule();
		flags = arch_local_irq_save();
		ctx->active[raw_ino] = false;
		arch_local_irq_restore(flags);
		if (mxfs_free_inode(ctx->fs, raw_ino))
			goto fail;
	}
	return;
fail:
	ctx->failed = true;
}

static void dispatch_workers(void (*entry)(void *), void *arg, unsigned int count)
{
	unsigned long flags = arch_local_irq_save();
	unsigned int created = 0;

	while (created < count && task_create(entry, arg))
		created++;
	check(created == count, "spawn MXFS inode test workers");
	if (created)
		task_idle_once();
	arch_local_irq_restore(flags);
}

static void inode_serial_tests(void *arg)
{
	(void)arg;
	test_format_and_codecs();
	test_lifecycle_and_rmw();
	test_validation_and_errors();
	test_fault_injection();
}

static void same_block_prep(void *arg)
{
	struct same_block_ctx *ctx = arg;
	bool prep_ok = true;

	for (u64 expected = 2; expected <= 13; expected++) {
		struct mxfs_disk_inode init;
		u64 ino = 0;

		if (mxfs_inode_create(ctx->fs, S_IFREG | 0644, &ino, &init) || ino != expected) {
			prep_ok = false;
			break;
		}
		init.uid = (u32)((expected - 2) / 4 + 1);
		if (mxfs_inode_write(ctx->fs, ino, &init)) {
			prep_ok = false;
			break;
		}
	}
	check(prep_ok, "prepare 12 sibling inodes in block 3");
}

static void same_block_verify(void *arg)
{
	struct same_block_ctx *ctx = arg;
	bool intact = !ctx->failed;
	struct mxfs_disk_inode root_after;

	if (mxfs_inode_read(ctx->fs, MXFS_ROOT_INO, &root_after) ||
	    root_after.mode != (S_IFDIR | 0755) || root_after.nlink != 2)
		intact = false;
	for (u64 ino = 2; ino <= 13; ino++) {
		struct mxfs_disk_inode cur;

		if (mxfs_inode_read(ctx->fs, ino, &cur) ||
		    cur.uid != (ino - 2) / 4 + 1 || cur.generation != 20 ||
		    cur.size != ino * 1024ULL + 20 || cur.mtime.sec != 1020)
			intact = false;
	}
	check(intact, "concurrent RMW on same inode block loses no updates");
}

static void churn_verify(void *arg)
{
	struct churn_ctx *ctx = arg;
	bool all_zero = true;

	for (u64 ino = 2; ino <= TEST_INODES; ino++)
		all_zero &= slot_is_zero(inode_slot(ino));
	check(!ctx->failed && all_zero && space_eq(ctx->fs, DATA_BLOCKS, TEST_INODES - 1),
	      "concurrent create/modify/delete never duplicates inos or leaks metadata");
}

void test_mxfs_inode(void)
{
	u64 pages = buddy_free_pages();
	size_t objects = slab_allocated_objects();
	struct same_block_ctx sb = { 0 };
	struct churn_ctx churn = { 0 };

	dispatch_workers(inode_serial_tests, NULL, 1);

	format_idisk();
	if (!mxfs_init(&idisk.dev, &sb.fs)) {
		dispatch_workers(same_block_prep, &sb, 1);
		dispatch_workers(same_block_worker, &sb, 3);
		dispatch_workers(same_block_verify, &sb, 1);
		mxfs_destroy(sb.fs);
	} else {
		check(false, "initialize same-block concurrency fs");
	}

	format_idisk();
	if (!mxfs_init(&idisk.dev, &churn.fs)) {
		dispatch_workers(churn_worker, &churn, 3);
		dispatch_workers(churn_verify, &churn, 1);
		mxfs_destroy(churn.fs);
	} else {
		check(false, "initialize churn concurrency fs");
	}

	check(buddy_free_pages() == pages && slab_allocated_objects() == objects,
	      "reclaim all MXFS inode test allocations and worker tasks");
}

/*
 * tests/test_mxfs.py 独占的 80 块（20 inode，跨块 3..4）QEMU 双启动持久化测试：
 * 第一次启动创建 2..18，通过分配器分配块 5、6、8 写入 inode 16 的两段 Extent，
 * 修改 2、17 并回收 3、15、18；第二次启动校验块/inode 位图、全部元数据、Extent 映射，
 * 并验证再次分配块会跳过 5、6、8（拿到 7 和 9），释放的 inode 编号也可重新分配。
 */
static void inode_persistence(void *arg)
{
	bool readback = *(bool *)arg;
	struct mxfs_disk_inode node;
	struct mxfs *fs;

	if (!boot_disk || boot_disk->sectors != 80 * SECTORS || mxfs_init(boot_disk, &fs)) {
		check(false, "open 80-block MXFS persistence disk");
		return;
	}
	if (!readback) {
		u64 ino = 0;
		u64 b0 = 0, b1 = 0, b_gap = 0, b2 = 0;
		bool ok = space_eq(fs, 75, 19);

		for (u64 expected = 2; expected <= 18; expected++) {
			u32 mode = (expected % 3 == 0) ? (S_IFDIR | 0750) : (S_IFREG | 0640);

			if (mxfs_inode_create(fs, mode, &ino, NULL) || ino != expected)
				ok = false;
		}
		check(ok, "create inodes 2..18 across two inode table blocks");

		check(!mxfs_inode_read(fs, 2, &node), "read inode 2 for update");
		node.mode = S_IFREG | 0600;
		node.nlink = 3;
		node.uid = 101;
		node.gid = 202;
		node.size = 0x100002000ULL;
		node.mtime = (struct mxfs_timestamp){ .sec = 1735689600LL, .nsec = 123456789U };
		node.flags = 0x11U;
		node.generation = 7;
		node.reserved[0] = 0xa5;
		node.reserved[23] = 0x5a;
		check(!mxfs_inode_write(fs, 2, &node), "persist modified inode 2");

		/* 通过真实块分配器申请 {5, 6, 8}（释放中间块 7 构造非连续两段 Extent）。 */
		check(!mxfs_alloc_block(fs, &b0) && b0 == 5 &&
		      !mxfs_alloc_block(fs, &b1) && b1 == 6 &&
		      !mxfs_alloc_block(fs, &b_gap) && b_gap == 7 &&
		      !mxfs_alloc_block(fs, &b2) && b2 == 8 &&
		      !mxfs_free_block(fs, b_gap),
		      "allocate real data blocks {5, 6, 8} for inode 16 extents");
		check(!mxfs_inode_read(fs, 16, &node), "read boundary inode 16 for extent update");
		node.size = 20480;
		node.blocks = 3;
		node.extent_root.header.entries = 2;
		node.extent_root.extents[0] = (struct mxfs_extent){ 0, 2, b0 };
		node.extent_root.extents[1] = (struct mxfs_extent){ 4, 1, b2 };
		check(!mxfs_inode_write(fs, 16, &node), "persist boundary inode 16 with allocated extents");

		check(!mxfs_inode_read(fs, 17, &node), "read boundary inode 17 for update");
		node.uid = 500;
		node.gid = 600;
		node.size = 4096;
		node.btime = (struct mxfs_timestamp){ .sec = 1700000000LL, .nsec = 999999999U };
		node.generation = 9;
		check(!mxfs_inode_write(fs, 17, &node), "persist boundary inode 17");

		check(!mxfs_inode_delete(fs, 3) && !mxfs_inode_delete(fs, 15) &&
		      !mxfs_inode_delete(fs, 18) && space_eq(fs, 72, 5),
		      "delete inodes 3, 15 and 18 with consistent free block/inode counts");
	} else {
		u64 next_blk0 = 0, next_blk1 = 0;

		check(space_eq(fs, 72, 5), "reconstruct free block and inode counts on second boot");
		check(!mxfs_inode_read(fs, 1, &node) && node.mode == (S_IFDIR | 0755) &&
		      node.nlink == 2, "verify root inode after reboot");
		check(!mxfs_inode_read(fs, 2, &node) &&
		      node.mode == (S_IFREG | 0600) && node.nlink == 3 &&
		      node.uid == 101 && node.gid == 202 && node.size == 0x100002000ULL &&
		      node.mtime.sec == 1735689600LL && node.mtime.nsec == 123456789U &&
		      node.flags == 0x11U && node.generation == 7 &&
		      node.reserved[0] == 0xa5 && node.reserved[23] == 0x5a,
		      "verify modified inode 2 metadata after reboot");
		check(!mxfs_inode_read(fs, 16, &node) &&
		      node.size == 20480 && node.blocks == 3 &&
		      node.extent_root.header.entries == 2 &&
		      node.extent_root.extents[0].length == 2 &&
		      node.extent_root.extents[0].physical_start == 5 &&
		      node.extent_root.extents[1].logical_start == 4 &&
		      node.extent_root.extents[1].physical_start == 8,
		      "verify boundary inode 16 and extent root after reboot");
		check(!mxfs_inode_read(fs, 17, &node) &&
		      node.uid == 500 && node.gid == 600 && node.size == 4096 &&
		      node.btime.sec == 1700000000LL && node.btime.nsec == 999999999U &&
		      node.generation == 9,
		      "verify boundary inode 17 after reboot");

		bool untouched_ok = true;
		for (u64 ino = 4; ino <= 14; ino++) {
			u32 mode = (ino % 3 == 0) ? (S_IFDIR | 0750) : (S_IFREG | 0640);

			if (mxfs_inode_read(fs, ino, &node) || node.mode != mode ||
			    node.nlink != (S_ISDIR(mode) ? 2U : 1U) || node.size != 0)
				untouched_ok = false;
		}
		check(untouched_ok, "verify all unmodified retained inodes 4..14 after reboot");
		check(mxfs_inode_read(fs, 3, &node) == -ENOENT &&
		      mxfs_inode_read(fs, 15, &node) == -ENOENT &&
		      mxfs_inode_read(fs, 18, &node) == -ENOENT &&
		      mxfs_inode_read(fs, 19, &node) == -ENOENT &&
		      mxfs_inode_read(fs, 20, &node) == -ENOENT,
		      "deleted and unallocated inodes remain unallocated after reboot");

		/* 验证重启后块分配器跳过 inode 16 占用的 5、6、8，依次分配空闲块 7 和 9。 */
		check(!mxfs_alloc_block(fs, &next_blk0) && next_blk0 == 7 &&
		      !mxfs_alloc_block(fs, &next_blk1) && next_blk1 == 9,
		      "skip inode 16 extent blocks {5, 6, 8} when allocating after reboot");

		const u64 expected_reuse[5] = { 3, 15, 18, 19, 20 };
		bool reused_ok = true;
		for (size_t i = 0; i < 5; i++) {
			u64 got = 0;

			if (mxfs_inode_create(fs, S_IFREG | 0644, &got, &node) ||
			    got != expected_reuse[i] || node.size != 0 || node.uid != 0)
				reused_ok = false;
		}
		check(reused_ok && space_eq(fs, 70, 0),
		      "reallocate freed inode numbers with consistent final free counts");
	}
	mxfs_destroy(fs);
}

void test_mxfs_inode_write(void)
{
	bool readback = false;

	dispatch_workers(inode_persistence, &readback, 1);
}

void test_mxfs_inode_readback(void)
{
	bool readback = true;

	dispatch_workers(inode_persistence, &readback, 1);
}
