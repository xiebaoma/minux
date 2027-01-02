/* Read-only offline consistency checker for MXFS v1 raw disk images. */
#define _FILE_OFFSET_BITS 64

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <minux/mxfs_format.h>

_Static_assert(sizeof(off_t) >= 8, "64-bit off_t is required");

enum {
	FSCK_OK          = 0,
	FSCK_CORRUPT     = 1,
	FSCK_OPERATIONAL = 2,

	MXFS_DT_DIR      = 4,
	MXFS_DT_REG      = 8,
};

#define MXFS_MAX_FILE_BYTES ((uint64_t)UINT32_MAX * MXFS_BLOCK_SIZE)

struct fsck_ctx {
	int fd;
	uint64_t image_blocks;
	struct mxfs_layout layout;

	uint8_t *disk_block_bitmap;
	uint8_t *disk_inode_bitmap;
	uint8_t *expected_block_bitmap;
	uint8_t *expected_inode_bitmap;
	uint8_t *claimed_data_bitmap;
	uint8_t *claimed_leaf_bitmap;
	uint8_t *inode_is_dir;
	uint8_t *slot_nonzero;
};

struct dir_name_slot {
	uint32_t hash;
	uint8_t len;
	bool used;
	char *name;
};

struct dir_name_set {
	struct dir_name_slot *slots;
	size_t capacity;
	size_t count;
};

static void __attribute__((format(printf, 1, 2), noreturn))
fail(const char *fmt, ...)
{
	va_list ap;

	fflush(stdout);
	fprintf(stderr, "ERROR: ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(FSCK_CORRUPT);
}

static void __attribute__((format(printf, 1, 2), noreturn))
fatal(const char *fmt, ...)
{
	va_list ap;

	fflush(stdout);
	fprintf(stderr, "fsck.mxfs: ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(FSCK_OPERATIONAL);
}

static void __attribute__((format(printf, 1, 2), noreturn))
fatal_errno(const char *fmt, ...)
{
	int saved = errno;
	va_list ap;

	fflush(stdout);
	fprintf(stderr, "fsck.mxfs: ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fprintf(stderr, ": %s\n", strerror(saved));
	exit(FSCK_OPERATIONAL);
}

static void *xcalloc(size_t nmemb, size_t size)
{
	void *ptr;

	if (!nmemb || !size)
		nmemb = size = 1;
	if (nmemb > SIZE_MAX / size)
		fatal("memory allocation size overflow");
	ptr = calloc(nmemb, size);
	if (!ptr)
		fatal("out of memory");
	return ptr;
}

static uint8_t *alloc_bitarray(uint64_t nbits)
{
	uint64_t nbytes = mxfs_ceil_div(nbits, 8);

	if (nbytes > SIZE_MAX)
		fatal("bitmap exceeds host address space");
	return xcalloc((size_t)nbytes, 1);
}

static uint16_t get_le16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get_le64(const uint8_t *p)
{
	uint64_t val = 0;

	for (unsigned int i = 0; i < 8; i++)
		val |= (uint64_t)p[i] << (8 * i);
	return val;
}

static bool is_zero_bytes(const uint8_t *buf, size_t len)
{
	for (size_t i = 0; i < len; i++)
		if (buf[i])
			return false;
	return true;
}

static bool bitmap_get(const uint8_t *map, uint64_t bit)
{
	return (map[bit / 8] & (1U << (bit % 8))) != 0;
}

static void bitmap_set(uint8_t *map, uint64_t bit)
{
	map[bit / 8] |= (uint8_t)(1U << (bit % 8));
}

static void pread_exact(int fd, uint64_t byte_offset, void *dst, size_t len)
{
	uint8_t *p = dst;
	size_t done = 0;

	if (byte_offset > (uint64_t)LLONG_MAX - len)
		fatal("image offset overflow");
	while (done < len) {
		ssize_t n = pread(fd, p + done, len - done, (off_t)(byte_offset + done));

		if (n < 0) {
			if (errno == EINTR)
				continue;
			fatal_errno("read at offset %" PRIu64, byte_offset + done);
		}
		if (n == 0)
			fail("unexpected end of image at offset %" PRIu64, byte_offset + done);
		done += (size_t)n;
	}
}

static void read_block(const struct fsck_ctx *ctx, uint64_t block, uint8_t *buf)
{
	if (block >= ctx->image_blocks || block > (uint64_t)LLONG_MAX / MXFS_BLOCK_SIZE)
		fail("physical block %" PRIu64 " out of image bounds (%" PRIu64 " blocks)",
		     block, ctx->image_blocks);
	pread_exact(ctx->fd, block * MXFS_BLOCK_SIZE, buf, MXFS_BLOCK_SIZE);
}

static void decode_timestamp(const uint8_t *src, struct mxfs_timestamp *ts)
{
	ts->sec = (int64_t)get_le64(src + MXFS_TS_SEC);
	ts->nsec = get_le32(src + MXFS_TS_NSEC);
	ts->reserved = get_le32(src + MXFS_TS_RESERVED);
}

static bool valid_timestamp(const struct mxfs_timestamp *ts)
{
	return ts->nsec < MXFS_NSEC_MAX && ts->reserved == 0;
}

static void decode_extent_header(const uint8_t *src, struct mxfs_extent_header *hdr)
{
	hdr->magic = get_le32(src + MXFS_EH_MAGIC);
	hdr->entries = get_le16(src + MXFS_EH_ENTRIES);
	hdr->depth = get_le16(src + MXFS_EH_DEPTH);
	hdr->flags = get_le32(src + MXFS_EH_FLAGS);
	hdr->reserved = get_le32(src + MXFS_EH_RESERVED);
}

static void decode_extent(const uint8_t *src, struct mxfs_extent *ext)
{
	ext->logical_start = get_le32(src + MXFS_EX_LOGICAL);
	ext->length = get_le32(src + MXFS_EX_LENGTH);
	ext->physical_start = get_le64(src + MXFS_EX_PHYSICAL);
}

static void decode_extent_index(const uint8_t *src, struct mxfs_extent_index *idx)
{
	idx->logical_start = get_le32(src + MXFS_EI_LOGICAL);
	idx->reserved = get_le32(src + MXFS_EI_RESERVED);
	idx->child_block = get_le64(src + MXFS_EI_CHILD);
}

static void decode_inode(const uint8_t *src, struct mxfs_disk_inode *inode)
{
	const uint8_t *root_raw = src + MXFS_INO_EXTENT_ROOT;
	uint16_t limit;

	memset(inode, 0, sizeof(*inode));
	inode->mode = get_le32(src + MXFS_INO_MODE);
	inode->nlink = get_le32(src + MXFS_INO_NLINK);
	inode->uid = get_le32(src + MXFS_INO_UID);
	inode->gid = get_le32(src + MXFS_INO_GID);
	inode->size = get_le64(src + MXFS_INO_SIZE);
	inode->blocks = get_le64(src + MXFS_INO_BLOCKS);
	decode_timestamp(src + MXFS_INO_ATIME, &inode->atime);
	decode_timestamp(src + MXFS_INO_MTIME, &inode->mtime);
	decode_timestamp(src + MXFS_INO_CTIME, &inode->ctime);
	decode_timestamp(src + MXFS_INO_BTIME, &inode->btime);
	inode->flags = get_le32(src + MXFS_INO_FLAGS);
	inode->generation = get_le32(src + MXFS_INO_GENERATION);
	memcpy(inode->reserved, src + MXFS_INO_RESERVED, MXFS_INO_RESERVED_LEN);

	decode_extent_header(root_raw, &inode->extent_root.header);
	limit = inode->extent_root.header.entries;
	if (limit > MXFS_EXTENT_ROOT_MAX)
		limit = MXFS_EXTENT_ROOT_MAX;
	for (uint16_t i = 0; i < limit; i++) {
		const uint8_t *entry = root_raw + MXFS_EXTENT_HEADER_SIZE +
				       (size_t)i * MXFS_EXTENT_ENTRY_SIZE;

		if (inode->extent_root.header.depth == 0)
			decode_extent(entry, &inode->extent_root.extents[i]);
		else
			decode_extent_index(entry, &inode->extent_root.indexes[i]);
	}
}

static void check_super_and_bitmaps(struct fsck_ctx *ctx, off_t file_size)
{
	uint8_t sb[MXFS_BLOCK_SIZE];
	struct mxfs_layout sb_layout, expected;
	uint32_t magic, version, block_size, inode_size;
	uint64_t root_ino, bmap_blocks, imap_blocks;

	if (file_size < (off_t)MXFS_BLOCK_SIZE)
		fail("image truncated: size %lld is smaller than one %u-byte block",
		     (long long)file_size, MXFS_BLOCK_SIZE);

	pread_exact(ctx->fd, 0, sb, MXFS_BLOCK_SIZE);
	magic = get_le32(sb + MXFS_SB_MAGIC);
	if (magic != MXFS_MAGIC)
		fail("invalid superblock magic 0x%08" PRIx32 " (expected 0x%08x)",
		     magic, MXFS_MAGIC);

	version = get_le32(sb + MXFS_SB_VERSION);
	if (version != MXFS_VERSION)
		fail("unsupported MXFS version %" PRIu32 " (expected %u)",
		     version, MXFS_VERSION);

	block_size = get_le32(sb + MXFS_SB_BLOCK_SIZE);
	if (block_size != MXFS_BLOCK_SIZE)
		fail("invalid superblock block_size %" PRIu32 " (expected %u)",
		     block_size, MXFS_BLOCK_SIZE);

	inode_size = get_le32(sb + MXFS_SB_INODE_SIZE);
	if (inode_size != MXFS_INODE_SIZE)
		fail("invalid superblock inode_size %" PRIu32 " (expected %u)",
		     inode_size, MXFS_INODE_SIZE);

	root_ino = get_le64(sb + MXFS_SB_ROOT_INO);
	if (root_ino != MXFS_ROOT_INO)
		fail("invalid superblock root_ino %" PRIu64 " (expected %u)",
		     root_ino, MXFS_ROOT_INO);

	sb_layout.block_count = get_le64(sb + MXFS_SB_BLOCK_COUNT);
	sb_layout.inode_count = get_le64(sb + MXFS_SB_INODE_COUNT);
	sb_layout.block_bitmap_start = get_le64(sb + MXFS_SB_BLOCK_BITMAP_START);
	sb_layout.inode_bitmap_start = get_le64(sb + MXFS_SB_INODE_BITMAP_START);
	sb_layout.inode_table_start = get_le64(sb + MXFS_SB_INODE_TABLE_START);
	sb_layout.data_start = get_le64(sb + MXFS_SB_DATA_START);

	if (file_size % MXFS_BLOCK_SIZE != 0)
		fail("image size %lld is not a multiple of block size %u",
		     (long long)file_size, MXFS_BLOCK_SIZE);
	ctx->image_blocks = (uint64_t)file_size / MXFS_BLOCK_SIZE;

	if (!sb_layout.block_count ||
	    !mxfs_compute_layout(sb_layout.block_count, sb_layout.inode_count, &expected))
		fail("invalid superblock block_count %" PRIu64 " or inode_count %" PRIu64,
		     sb_layout.block_count, sb_layout.inode_count);

	if (ctx->image_blocks < sb_layout.block_count)
		fail("image truncated: superblock block_count=%" PRIu64 ", image has %" PRIu64 " blocks",
		     sb_layout.block_count, ctx->image_blocks);
	if (ctx->image_blocks != sb_layout.block_count)
		fail("image size mismatch: superblock block_count=%" PRIu64 ", image has %" PRIu64 " blocks",
		     sb_layout.block_count, ctx->image_blocks);

	if (sb_layout.block_bitmap_start != expected.block_bitmap_start ||
	    sb_layout.inode_bitmap_start != expected.inode_bitmap_start ||
	    sb_layout.inode_table_start != expected.inode_table_start ||
	    sb_layout.data_start != expected.data_start)
		fail("invalid superblock region layout (block_bitmap=%" PRIu64
		     ", inode_bitmap=%" PRIu64 ", inode_table=%" PRIu64 ", data_start=%" PRIu64 ")",
		     sb_layout.block_bitmap_start, sb_layout.inode_bitmap_start,
		     sb_layout.inode_table_start, sb_layout.data_start);

	ctx->layout = expected;
	bmap_blocks = expected.inode_bitmap_start - expected.block_bitmap_start;
	imap_blocks = expected.inode_table_start - expected.inode_bitmap_start;
	if (bmap_blocks > SIZE_MAX / MXFS_BLOCK_SIZE ||
	    imap_blocks > SIZE_MAX / MXFS_BLOCK_SIZE)
		fatal("bitmap size exceeds host memory limits");

	ctx->disk_block_bitmap = xcalloc((size_t)bmap_blocks, MXFS_BLOCK_SIZE);
	ctx->expected_block_bitmap = xcalloc((size_t)bmap_blocks, MXFS_BLOCK_SIZE);
	ctx->claimed_data_bitmap = alloc_bitarray(expected.block_count);
	ctx->claimed_leaf_bitmap = alloc_bitarray(expected.block_count);

	ctx->disk_inode_bitmap = xcalloc((size_t)imap_blocks, MXFS_BLOCK_SIZE);
	ctx->expected_inode_bitmap = xcalloc((size_t)imap_blocks, MXFS_BLOCK_SIZE);
	ctx->inode_is_dir = alloc_bitarray(expected.inode_count);
	ctx->slot_nonzero = alloc_bitarray(expected.inode_count);

	for (uint64_t i = 0; i < bmap_blocks; i++)
		read_block(ctx, expected.block_bitmap_start + i,
			   ctx->disk_block_bitmap + (size_t)i * MXFS_BLOCK_SIZE);
	for (uint64_t i = 0; i < imap_blocks; i++)
		read_block(ctx, expected.inode_bitmap_start + i,
			   ctx->disk_inode_bitmap + (size_t)i * MXFS_BLOCK_SIZE);

	for (uint64_t b = 0; b < expected.data_start; b++) {
		if (!bitmap_get(ctx->disk_block_bitmap, b))
			fail("metadata block %" PRIu64 " is marked free in block bitmap", b);
		bitmap_set(ctx->expected_block_bitmap, b);
	}
	for (uint64_t b = expected.block_count; b < bmap_blocks * MXFS_BITS_PER_BLOCK; b++) {
		if (!bitmap_get(ctx->disk_block_bitmap, b))
			fail("block bitmap reserved tail bit %" PRIu64 " is clear", b);
		bitmap_set(ctx->expected_block_bitmap, b);
	}
	for (uint64_t b = expected.inode_count; b < imap_blocks * MXFS_BITS_PER_BLOCK; b++) {
		if (!bitmap_get(ctx->disk_inode_bitmap, b))
			fail("inode bitmap reserved tail bit %" PRIu64 " is clear", b);
		bitmap_set(ctx->expected_inode_bitmap, b);
	}
	if (!bitmap_get(ctx->disk_inode_bitmap, MXFS_ROOT_INO - 1))
		fail("root inode %u is marked free in inode bitmap", MXFS_ROOT_INO);
}

static void claim_leaf_block(struct fsck_ctx *ctx, uint64_t ino, uint64_t blk)
{
	if (blk < ctx->layout.data_start || blk >= ctx->layout.block_count)
		fail("inode %" PRIu64 " extent index references out-of-range block %" PRIu64,
		     ino, blk);
	if (bitmap_get(ctx->claimed_leaf_bitmap, blk))
		fail("duplicate physical block %" PRIu64 " (extent leaf referenced multiple times, inode %" PRIu64 ")",
		     blk, ino);
	if (bitmap_get(ctx->claimed_data_bitmap, blk))
		fail("duplicate physical block %" PRIu64 " (extent leaf in inode %" PRIu64 " conflicts with data block)",
		     blk, ino);
	if (!bitmap_get(ctx->disk_block_bitmap, blk))
		fail("inode %" PRIu64 " references free block %" PRIu64, ino, blk);
	bitmap_set(ctx->claimed_leaf_bitmap, blk);
	bitmap_set(ctx->expected_block_bitmap, blk);
}

static void claim_data_block(struct fsck_ctx *ctx, uint64_t ino, uint64_t blk)
{
	if (bitmap_get(ctx->claimed_leaf_bitmap, blk))
		fail("duplicate physical block %" PRIu64 " (data block in inode %" PRIu64 " conflicts with extent leaf)",
		     blk, ino);
	if (bitmap_get(ctx->claimed_data_bitmap, blk))
		fail("duplicate physical block %" PRIu64 " (inode %" PRIu64 ")", blk, ino);
	if (!bitmap_get(ctx->disk_block_bitmap, blk))
		fail("inode %" PRIu64 " references free block %" PRIu64, ino, blk);
	bitmap_set(ctx->claimed_data_bitmap, blk);
	bitmap_set(ctx->expected_block_bitmap, blk);
}

struct extent_scan {
	uint64_t prev_end;
	uint64_t data_blocks;
	uint64_t limit_blocks;
	bool have_prev;
	bool is_dir;
};

static void check_one_extent(struct fsck_ctx *ctx, uint64_t ino,
			     const struct mxfs_extent *ext, struct extent_scan *scan)
{
	uint64_t logical_end;

	if (!ext->length)
		fail("inode %" PRIu64 " has zero-length extent at logical block %" PRIu32,
		     ino, ext->logical_start);
	if (ext->length > UINT32_MAX - ext->logical_start)
		fail("inode %" PRIu64 " extent logical range [%" PRIu32 ", +%" PRIu32 ") overflows u32",
		     ino, ext->logical_start, ext->length);
	logical_end = (uint64_t)ext->logical_start + ext->length;

	if (scan->have_prev && ext->logical_start < scan->prev_end)
		fail("inode %" PRIu64 " has overlapping or out-of-order extent at logical block %" PRIu32,
		     ino, ext->logical_start);
	if (scan->is_dir && ext->logical_start != scan->prev_end)
		fail("directory inode %" PRIu64 " has logical hole before block %" PRIu32,
		     ino, ext->logical_start);
	if (logical_end > scan->limit_blocks)
		fail("inode %" PRIu64 " maps logical block %" PRIu64 " beyond EOF (size blocks %" PRIu64 ")",
		     ino, logical_end - 1, scan->limit_blocks);

	if (ext->physical_start < ctx->layout.data_start ||
	    ext->physical_start >= ctx->layout.block_count ||
	    ext->length > ctx->layout.block_count - ext->physical_start)
		fail("inode %" PRIu64 " extent physical range [%" PRIu64 ", +%" PRIu32 ") out of data area",
		     ino, ext->physical_start, ext->length);

	for (uint32_t k = 0; k < ext->length; k++)
		claim_data_block(ctx, ino, ext->physical_start + k);

	scan->have_prev = true;
	scan->prev_end = logical_end;
	scan->data_blocks += ext->length;
}

static void check_inode_extents(struct fsck_ctx *ctx, uint64_t ino,
				const struct mxfs_disk_inode *inode, bool is_dir)
{
	const struct mxfs_extent_root *root = &inode->extent_root;
	const struct mxfs_extent_header *hdr = &root->header;
	struct extent_scan scan = {
		.limit_blocks = mxfs_ceil_div(inode->size, MXFS_BLOCK_SIZE),
		.is_dir = is_dir,
	};
	uint64_t leaf_blocks = 0;

	if (hdr->magic != MXFS_EXTENT_MAGIC)
		fail("inode %" PRIu64 " has bad extent root magic 0x%08" PRIx32, ino, hdr->magic);
	if (hdr->depth > MXFS_EXTENT_MAX_DEPTH)
		fail("inode %" PRIu64 " has unsupported extent depth %" PRIu16, ino, hdr->depth);
	if (hdr->entries > MXFS_EXTENT_ROOT_MAX)
		fail("inode %" PRIu64 " extent root entries %" PRIu16 " exceeds max %u",
		     ino, hdr->entries, MXFS_EXTENT_ROOT_MAX);
	if (hdr->flags || hdr->reserved)
		fail("inode %" PRIu64 " extent root has non-zero flags or reserved field", ino);
	if (hdr->depth > 0 && hdr->entries == 0)
		fail("inode %" PRIu64 " depth-1 extent root has zero entries", ino);

	if (hdr->depth == 0) {
		for (uint16_t i = 0; i < hdr->entries; i++)
			check_one_extent(ctx, ino, &root->extents[i], &scan);
	} else {
		uint8_t leaf_buf[MXFS_BLOCK_SIZE];

		leaf_blocks = hdr->entries;
		for (uint16_t i = 0; i < hdr->entries; i++) {
			const struct mxfs_extent_index *idx = &root->indexes[i];

			if (idx->reserved)
				fail("inode %" PRIu64 " extent index %u has non-zero reserved field",
				     ino, i);
			if (i > 0 && root->indexes[i - 1].logical_start >= idx->logical_start)
				fail("inode %" PRIu64 " extent index %u logical_start %" PRIu32 " is not strictly increasing",
				     ino, i, idx->logical_start);
			claim_leaf_block(ctx, ino, idx->child_block);
		}
		for (uint16_t i = 0; i < hdr->entries; i++) {
			const struct mxfs_extent_index *idx = &root->indexes[i];
			struct mxfs_extent_header lhdr;

			read_block(ctx, idx->child_block, leaf_buf);
			decode_extent_header(leaf_buf, &lhdr);
			if (lhdr.magic != MXFS_EXTENT_MAGIC)
				fail("inode %" PRIu64 " extent leaf block %" PRIu64 " has bad magic 0x%08" PRIx32,
				     ino, idx->child_block, lhdr.magic);
			if (lhdr.depth != 0)
				fail("inode %" PRIu64 " extent leaf block %" PRIu64 " has invalid depth %" PRIu16,
				     ino, idx->child_block, lhdr.depth);
			if (lhdr.entries == 0 || lhdr.entries > MXFS_EXTENT_NODE_MAX)
				fail("inode %" PRIu64 " extent leaf block %" PRIu64 " has invalid entries %" PRIu16,
				     ino, idx->child_block, lhdr.entries);
			if (lhdr.flags || lhdr.reserved)
				fail("inode %" PRIu64 " extent leaf block %" PRIu64 " has non-zero flags or reserved field",
				     ino, idx->child_block);

			for (uint16_t j = 0; j < lhdr.entries; j++) {
				struct mxfs_extent ext;

				decode_extent(leaf_buf + MXFS_EXTENT_HEADER_SIZE +
					      (size_t)j * MXFS_EXTENT_ENTRY_SIZE, &ext);
				if (j == 0 && ext.logical_start != idx->logical_start)
					fail("inode %" PRIu64 " extent index %u logical_start %" PRIu32
					     " mismatches leaf block %" PRIu64 " first extent %" PRIu32,
					     ino, i, idx->logical_start, idx->child_block, ext.logical_start);
				check_one_extent(ctx, ino, &ext, &scan);
			}
		}
	}

	if (is_dir && scan.data_blocks != scan.limit_blocks)
		fail("directory inode %" PRIu64 " has trailing logical hole (mapped %" PRIu64 " of %" PRIu64 " blocks)",
		     ino, scan.data_blocks, scan.limit_blocks);
	if (inode->blocks != scan.data_blocks + leaf_blocks)
		fail("inode %" PRIu64 " blocks=%" PRIu64 " mismatches actual mapped blocks %" PRIu64,
		     ino, inode->blocks, scan.data_blocks + leaf_blocks);
}

static void check_inodes_and_extents(struct fsck_ctx *ctx)
{
	uint8_t table_buf[MXFS_BLOCK_SIZE];
	uint64_t data_blocks = ctx->layout.block_count - ctx->layout.data_start;

	for (uint64_t blk = ctx->layout.inode_table_start; blk < ctx->layout.data_start; blk++) {
		uint64_t base_ino = (blk - ctx->layout.inode_table_start) * MXFS_INODES_PER_BLOCK;

		read_block(ctx, blk, table_buf);
		for (unsigned int slot = 0; slot < MXFS_INODES_PER_BLOCK; slot++) {
			uint64_t ino = base_ino + slot + 1;
			const uint8_t *raw = table_buf + slot * MXFS_INODE_SIZE;
			struct mxfs_disk_inode inode;
			uint32_t type;
			bool is_dir;

			if (ino > ctx->layout.inode_count) {
				if (!is_zero_bytes(raw, MXFS_INODE_SIZE))
					fail("unused inode table slot %" PRIu64 " beyond inode_count is not zeroed",
					     ino);
				continue;
			}
			if (!bitmap_get(ctx->disk_inode_bitmap, ino - 1)) {
				if (!is_zero_bytes(raw, MXFS_INODE_SIZE))
					bitmap_set(ctx->slot_nonzero, ino - 1);
				continue;
			}
			if (ino == MXFS_ROOT_INO && is_zero_bytes(raw, MXFS_INODE_SIZE))
				fail("root inode 1 is uninitialized");

			decode_inode(raw, &inode);
			if (inode.mode & ~MXFS_MODE_ALL)
				fail("inode %" PRIu64 " has invalid mode bits 0%o", ino, inode.mode);
			type = inode.mode & MXFS_MODE_TYPE;
			if (type != MXFS_MODE_REG && type != MXFS_MODE_DIR)
				fail("inode %" PRIu64 " has unsupported file type 0%o", ino, inode.mode);
			is_dir = (type == MXFS_MODE_DIR);
			if (ino == MXFS_ROOT_INO && !is_dir)
				fail("root inode 1 is not a directory (mode=0%o)", inode.mode);
			if (is_dir)
				bitmap_set(ctx->inode_is_dir, ino - 1);

			if (!is_dir && inode.nlink != 1)
				fail("regular file inode %" PRIu64 " has invalid nlink %" PRIu32 " (expected 1)",
				     ino, inode.nlink);
			if (is_dir && inode.nlink < 2)
				fail("directory inode %" PRIu64 " has invalid nlink %" PRIu32 " (< 2)",
				     ino, inode.nlink);

			if (inode.size > MXFS_MAX_FILE_BYTES)
				fail("inode %" PRIu64 " size %" PRIu64 " exceeds maximum file size",
				     ino, inode.size);
			if (is_dir && inode.size % MXFS_BLOCK_SIZE != 0)
				fail("directory inode %" PRIu64 " size %" PRIu64 " is not a multiple of %u",
				     ino, inode.size, MXFS_BLOCK_SIZE);
			if (inode.blocks > data_blocks)
				fail("inode %" PRIu64 " blocks %" PRIu64 " exceeds data area (%" PRIu64 " blocks)",
				     ino, inode.blocks, data_blocks);

			if (!valid_timestamp(&inode.atime) || !valid_timestamp(&inode.mtime) ||
			    !valid_timestamp(&inode.ctime) || !valid_timestamp(&inode.btime))
				fail("inode %" PRIu64 " has invalid timestamp field", ino);

			check_inode_extents(ctx, ino, &inode, is_dir);
		}
	}
}

static uint32_t hash_bytes(const char *s, size_t len)
{
	uint32_t h = 2166136261U;

	for (size_t i = 0; i < len; i++) {
		h ^= (uint8_t)s[i];
		h *= 16777619U;
	}
	return h;
}

static void dir_names_free(struct dir_name_set *set)
{
	for (size_t i = 0; i < set->capacity; i++)
		free(set->slots[i].name);
	free(set->slots);
	*set = (struct dir_name_set){ 0 };
}

static void dir_names_grow(struct dir_name_set *set)
{
	size_t new_cap = set->capacity ? set->capacity * 2 : 64;
	struct dir_name_slot *new_slots;

	if (new_cap <= set->capacity)
		fatal("directory hash table capacity overflow");
	new_slots = xcalloc(new_cap, sizeof(*new_slots));
	for (size_t i = 0; i < set->capacity; i++) {
		struct dir_name_slot *old = &set->slots[i];

		if (!old->used)
			continue;
		size_t idx = old->hash & (new_cap - 1);
		while (new_slots[idx].used)
			idx = (idx + 1) & (new_cap - 1);
		new_slots[idx] = *old;
	}
	free(set->slots);
	set->slots = new_slots;
	set->capacity = new_cap;
}

static bool dir_names_insert(struct dir_name_set *set, const char *name, uint8_t len)
{
	uint32_t h;
	size_t idx;
	char *copy;

	if (set->count * 2 >= set->capacity)
		dir_names_grow(set);
	h = hash_bytes(name, len);
	idx = h & (set->capacity - 1);
	while (set->slots[idx].used) {
		if (set->slots[idx].hash == h && set->slots[idx].len == len &&
		    !memcmp(set->slots[idx].name, name, len))
			return false;
		idx = (idx + 1) & (set->capacity - 1);
	}
	copy = xcalloc((size_t)len + 1, 1);
	memcpy(copy, name, len);
	set->slots[idx] = (struct dir_name_slot){
		.hash = h, .len = len, .used = true, .name = copy,
	};
	set->count++;
	return true;
}

struct dir_queue {
	uint64_t *items;
	size_t head;
	size_t tail;
	size_t capacity;
};

static void queue_push(struct dir_queue *q, uint64_t ino)
{
	if (q->tail == q->capacity) {
		size_t new_cap = q->capacity ? q->capacity * 2 : 64;

		if (new_cap <= q->capacity || new_cap > SIZE_MAX / sizeof(*q->items))
			fatal("directory queue capacity overflow");
		uint64_t *next = realloc(q->items, new_cap * sizeof(*q->items));
		if (!next)
			fatal("out of memory");
		q->items = next;
		q->capacity = new_cap;
	}
	q->items[q->tail++] = ino;
}

static bool valid_entry_name(const char *name, uint8_t len)
{
	if (!len)
		return false;
	if ((len == 1 && name[0] == '.') || (len == 2 && name[0] == '.' && name[1] == '.'))
		return false;
	for (uint8_t i = 0; i < len; i++)
		if (name[i] == '\0' || name[i] == '/')
			return false;
	return true;
}

static void check_dir_block(struct fsck_ctx *ctx, uint64_t dir_ino, uint64_t phys_blk,
			    struct dir_name_set *names, struct dir_queue *queue,
			    uint64_t *subdirs)
{
	uint8_t buf[MXFS_BLOCK_SIZE];

	read_block(ctx, phys_blk, buf);
	for (unsigned int off = 0; off < MXFS_BLOCK_SIZE;) {
		unsigned int left = MXFS_BLOCK_SIZE - off;
		const uint8_t *p = buf + off;
		uint64_t target_ino;
		uint16_t rec_len;
		uint8_t name_len, type;
		const char *name;
		bool target_is_dir;

		if (left < MXFS_DIR_MIN)
			fail("directory inode %" PRIu64 " block %" PRIu64 " offset %u leaves %u trailing bytes",
			     dir_ino, phys_blk, off, left);

		target_ino = get_le64(p + MXFS_DE_INO);
		rec_len = get_le16(p + MXFS_DE_REC_LEN);
		name_len = p[MXFS_DE_NAME_LEN];
		type = p[MXFS_DE_TYPE];
		name = (const char *)(p + MXFS_DE_NAME);

		if (rec_len < MXFS_DIR_MIN || rec_len % MXFS_DIR_ALIGN != 0 || rec_len > left)
			fail("directory inode %" PRIu64 " block %" PRIu64 " offset %u has invalid rec_len %u",
			     dir_ino, phys_blk, off, rec_len);
		if (name_len > rec_len - MXFS_DE_NAME)
			fail("directory inode %" PRIu64 " block %" PRIu64 " offset %u name_len %u exceeds rec_len %u",
			     dir_ino, phys_blk, off, name_len, rec_len);

		if (target_ino != 0) {
			if (!valid_entry_name(name, name_len))
				fail("directory inode %" PRIu64 " block %" PRIu64 " offset %u has illegal entry name",
				     dir_ino, phys_blk, off);
			if (!dir_names_insert(names, name, name_len))
				fail("directory inode %" PRIu64 " has duplicate filename '%.*s'",
				     dir_ino, (int)name_len, name);
			if (target_ino > ctx->layout.inode_count)
				fail("directory inode %" PRIu64 " entry '%.*s' references out-of-range inode %" PRIu64,
				     dir_ino, (int)name_len, name, target_ino);
			if (!bitmap_get(ctx->disk_inode_bitmap, target_ino - 1))
				fail("directory inode %" PRIu64 " entry '%.*s' references free inode %" PRIu64,
				     dir_ino, (int)name_len, name, target_ino);
			if (type != MXFS_DT_REG && type != MXFS_DT_DIR)
				fail("directory inode %" PRIu64 " entry '%.*s' has invalid type %u",
				     dir_ino, (int)name_len, name, type);

			target_is_dir = bitmap_get(ctx->inode_is_dir, target_ino - 1);
			if ((type == MXFS_DT_DIR) != target_is_dir)
				fail("directory inode %" PRIu64 " entry '%.*s' type %u mismatches inode %" PRIu64 " mode",
				     dir_ino, (int)name_len, name, type, target_ino);

			if (bitmap_get(ctx->expected_inode_bitmap, target_ino - 1)) {
				if (target_is_dir)
					fail("directory cycle or duplicate directory link: directory inode %" PRIu64
					     " entry '%.*s' references directory inode %" PRIu64,
					     dir_ino, (int)name_len, name, target_ino);
				fail("directory inode %" PRIu64 " entry '%.*s' multiply references inode %" PRIu64
				     " (hard links unsupported)",
				     dir_ino, (int)name_len, name, target_ino);
			}
			bitmap_set(ctx->expected_inode_bitmap, target_ino - 1);
			if (target_is_dir) {
				(*subdirs)++;
				queue_push(queue, target_ino);
			}
		}
		off += rec_len;
	}
}

static void check_directories(struct fsck_ctx *ctx)
{
	struct dir_queue queue = { 0 };
	uint8_t ibuf[MXFS_BLOCK_SIZE];
	uint8_t lbuf[MXFS_BLOCK_SIZE];

	bitmap_set(ctx->expected_inode_bitmap, MXFS_ROOT_INO - 1);
	queue_push(&queue, MXFS_ROOT_INO);

	while (queue.head < queue.tail) {
		uint64_t dir_ino = queue.items[queue.head++];
		struct mxfs_disk_inode dir;
		struct dir_name_set names = { 0 };
		uint64_t iblk, subdirs = 0;
		unsigned int ioff;

		if (!mxfs_inode_loc(&ctx->layout, dir_ino, &iblk, &ioff))
			fail("cannot locate directory inode %" PRIu64, dir_ino);
		read_block(ctx, iblk, ibuf);
		decode_inode(ibuf + ioff, &dir);

		if (dir.extent_root.header.depth == 0) {
			for (uint16_t i = 0; i < dir.extent_root.header.entries; i++) {
				const struct mxfs_extent *ext = &dir.extent_root.extents[i];

				for (uint32_t k = 0; k < ext->length; k++)
					check_dir_block(ctx, dir_ino, ext->physical_start + k,
							&names, &queue, &subdirs);
			}
		} else {
			for (uint16_t i = 0; i < dir.extent_root.header.entries; i++) {
				uint64_t child = dir.extent_root.indexes[i].child_block;
				struct mxfs_extent_header lhdr;

				read_block(ctx, child, lbuf);
				decode_extent_header(lbuf, &lhdr);
				for (uint16_t j = 0; j < lhdr.entries; j++) {
					struct mxfs_extent ext;

					decode_extent(lbuf + MXFS_EXTENT_HEADER_SIZE +
						      (size_t)j * MXFS_EXTENT_ENTRY_SIZE, &ext);
					for (uint32_t k = 0; k < ext.length; k++)
						check_dir_block(ctx, dir_ino, ext.physical_start + k,
								&names, &queue, &subdirs);
				}
			}
		}
		dir_names_free(&names);

		if (subdirs > UINT32_MAX - 2U || dir.nlink != 2U + (uint32_t)subdirs)
			fail("directory inode %" PRIu64 " has nlink %" PRIu32
			     ", expected %" PRIu64 " (2 + %" PRIu64 " subdirectories)",
			     dir_ino, dir.nlink, 2 + subdirs, subdirs);
	}
	free(queue.items);
}

static void check_global_space(const struct fsck_ctx *ctx)
{
	for (uint64_t ino = 1; ino <= ctx->layout.inode_count; ino++) {
		bool exp = bitmap_get(ctx->expected_inode_bitmap, ino - 1);
		bool dsk = bitmap_get(ctx->disk_inode_bitmap, ino - 1);

		if (exp && !dsk)
			fail("referenced inode %" PRIu64 " is marked free in inode bitmap", ino);
		if (!exp && dsk)
			fail("allocated but unreachable inode %" PRIu64, ino);
		if (!dsk && bitmap_get(ctx->slot_nonzero, ino - 1))
			fail("free inode %" PRIu64 " has non-zero on-disk slot", ino);
	}

	for (uint64_t blk = ctx->layout.data_start; blk < ctx->layout.block_count; blk++) {
		bool exp = bitmap_get(ctx->expected_block_bitmap, blk);
		bool dsk = bitmap_get(ctx->disk_block_bitmap, blk);

		if (exp && !dsk)
			fail("referenced block %" PRIu64 " is marked free in block bitmap", blk);
		if (!exp && dsk)
			fail("allocated but unreferenced block %" PRIu64, blk);
	}
}

static void destroy_ctx(struct fsck_ctx *ctx)
{
	free(ctx->disk_block_bitmap);
	free(ctx->disk_inode_bitmap);
	free(ctx->expected_block_bitmap);
	free(ctx->expected_inode_bitmap);
	free(ctx->claimed_data_bitmap);
	free(ctx->claimed_leaf_bitmap);
	free(ctx->inode_is_dir);
	free(ctx->slot_nonzero);
	if (ctx->fd >= 0 && close(ctx->fd) != 0)
		fatal_errno("close");
}

int main(int argc, char **argv)
{
	struct fsck_ctx ctx = { .fd = -1 };
	struct stat st;
	const char *path;

	if (argc != 2 || argv[1][0] == '-')
		fatal("usage: fsck.mxfs disk.img");
	path = argv[1];
	ctx.fd = open(path, O_RDONLY);
	if (ctx.fd < 0)
		fatal_errno("%s", path);
	if (fstat(ctx.fd, &st) != 0)
		fatal_errno("stat %s", path);
	if (!S_ISREG(st.st_mode))
		fatal("%s is not a regular file", path);
	if (st.st_size < 0)
		fatal("invalid file size for %s", path);

	check_super_and_bitmaps(&ctx, st.st_size);
	check_inodes_and_extents(&ctx);
	check_directories(&ctx);
	check_global_space(&ctx);
	destroy_ctx(&ctx);

	printf("MXFS filesystem check\n\n"
	       "Superblock:     OK\n"
	       "Inode table:    OK\n"
	       "Extent trees:   OK\n"
	       "Directories:    OK\n"
	       "Block bitmap:   OK\n"
	       "Inode bitmap:   OK\n\n"
	       "Filesystem is clean.\n");
	return FSCK_OK;
}
