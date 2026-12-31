/* Format an existing raw image without truncating it or clearing its data area. */
#include <err.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <minux/mxfs_format.h>

#define BYTES_PER_INODE 16384U

static void put_le32(uint8_t *p, uint32_t value)
{
	for (unsigned int i = 0; i < 4; i++)
		p[i] = (uint8_t)(value >> (8 * i));
}

static void put_le64(uint8_t *p, uint64_t value)
{
	for (unsigned int i = 0; i < 8; i++)
		p[i] = (uint8_t)(value >> (8 * i));
}

static void mxfs_encode_super(uint8_t *buf, const struct mxfs_layout *layout)
{
	memset(buf, 0, MXFS_BLOCK_SIZE);
	put_le32(buf + MXFS_SB_MAGIC, MXFS_MAGIC);
	put_le32(buf + MXFS_SB_VERSION, MXFS_VERSION);
	put_le32(buf + MXFS_SB_BLOCK_SIZE, MXFS_BLOCK_SIZE);
	put_le32(buf + MXFS_SB_INODE_SIZE, MXFS_INODE_SIZE);
	put_le64(buf + MXFS_SB_BLOCK_COUNT, layout->block_count);
	put_le64(buf + MXFS_SB_INODE_COUNT, layout->inode_count);
	put_le64(buf + MXFS_SB_BLOCK_BITMAP_START, layout->block_bitmap_start);
	put_le64(buf + MXFS_SB_INODE_BITMAP_START, layout->inode_bitmap_start);
	put_le64(buf + MXFS_SB_INODE_TABLE_START, layout->inode_table_start);
	put_le64(buf + MXFS_SB_DATA_START, layout->data_start);
	put_le64(buf + MXFS_SB_ROOT_INO, MXFS_ROOT_INO);
}

static void check_blank(int fd, off_t size)
{
	static const uint8_t zero[64 * 1024];
	uint8_t buf[sizeof(zero)];

	while (size > 0) {
		size_t len = size < (off_t)sizeof(buf) ? (size_t)size : sizeof(buf);
		ssize_t n = read(fd, buf, len);

		if (n < 0)
			err(1, "read");
		if (!n)
			errx(1, "unexpected end of image");
		if (memcmp(buf, zero, (size_t)n))
			errx(1, "image is not blank (use --force to reformat)");
		size -= n;
	}
}

/* All writes are below data_start, bounded by the original off_t file size. */
static void write_block(int fd, uint64_t block, const uint8_t *buf)
{
	off_t offset = (off_t)(block * MXFS_BLOCK_SIZE);
	ssize_t n = pwrite(fd, buf, MXFS_BLOCK_SIZE, offset);

	if (n < 0)
		err(1, "write block %" PRIu64, block);
	if (n != MXFS_BLOCK_SIZE)
		errx(1, "short write at block %" PRIu64, block);
}

/* Both bitmaps have one free interval [used, count), indexed from bit zero. */
static void write_bitmap(int fd, uint64_t start, uint64_t count, uint64_t used)
{
	for (uint64_t base = 0; base < count; base += MXFS_BITS_PER_BLOCK) {
		uint8_t buf[MXFS_BLOCK_SIZE] = { 0 };

		for (unsigned int bit = 0; bit < MXFS_BITS_PER_BLOCK; bit++)
			if (base + bit < used || base + bit >= count)
				buf[bit / 8] |= 1U << (bit % 8);
		write_block(fd, start++, buf);
	}
}

static void mxfs_encode_root_inode(uint8_t *buf)
{
	memset(buf, 0, MXFS_INODE_SIZE);
	put_le32(buf + MXFS_INO_MODE, MXFS_ROOT_MODE);
	put_le32(buf + MXFS_INO_NLINK, MXFS_ROOT_NLINK);
	put_le32(buf + MXFS_INO_EXTENT_ROOT + MXFS_EH_MAGIC, MXFS_EXTENT_MAGIC);
}

static void format_image(int fd, const struct mxfs_layout *layout, bool force)
{
	uint8_t buf[MXFS_BLOCK_SIZE] = { 0 };
	uint64_t root_block;
	unsigned int root_offset;

	/* Invalidate a previous signature before replacing its metadata. */
	if (force)
		write_block(fd, 0, buf);
	write_bitmap(fd, layout->block_bitmap_start, layout->block_count, layout->data_start);
	write_bitmap(fd, layout->inode_bitmap_start, layout->inode_count, 1);
	if (!mxfs_inode_loc(layout, MXFS_ROOT_INO, &root_block, &root_offset))
		errx(1, "invalid root inode location");
	for (uint64_t block = layout->inode_table_start; block < layout->data_start; block++) {
		memset(buf, 0, MXFS_BLOCK_SIZE);
		if (block == root_block)
			mxfs_encode_root_inode(buf + root_offset);
		write_block(fd, block, buf);
	}
	mxfs_encode_super(buf, layout);
	write_block(fd, 0, buf);
	if (fsync(fd))
		err(1, "fsync");
}

int main(int argc, char **argv)
{
	struct mxfs_layout layout;
	struct flock lock = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
	struct stat st;
	uint64_t size;
	bool force = argc > 1 && (!strcmp(argv[1], "--force") || !strcmp(argv[1], "-f"));
	const char *path;
	int fd;

	if (argc != 2 + force || argv[argc - 1][0] == '-')
		errx(1, "usage: mkfs.mxfs [-f|--force] disk.img");
	path = argv[argc - 1];
	fd = open(path, O_RDWR | O_NOFOLLOW);
	if (fd < 0)
		err(1, "%s", path);
	if (fcntl(fd, F_SETLK, &lock))
		err(1, "lock %s", path);
	if (fstat(fd, &st))
		err(1, "stat %s", path);
	if (!S_ISREG(st.st_mode))
		errx(1, "%s is not a regular file", path);
	if (st.st_size < 0 || st.st_size % MXFS_BLOCK_SIZE)
		errx(1, "image size must be a multiple of %u bytes", MXFS_BLOCK_SIZE);
	size = (uint64_t)st.st_size;
	if (!mxfs_compute_layout(size / MXFS_BLOCK_SIZE, size / BYTES_PER_INODE, &layout))
		errx(1, "image too small for MXFS metadata and one data block");
	if (!force)
		check_blank(fd, st.st_size);
	format_image(fd, &layout, force);
	if (close(fd))
		err(1, "close %s", path);

	printf("%s: MXFS v%u, %" PRIu64 " blocks (%u B), %" PRIu64 " inodes (%u B)\n",
	       path, MXFS_VERSION, layout.block_count, MXFS_BLOCK_SIZE, layout.inode_count, MXFS_INODE_SIZE);
	printf("superblock=0 block_bitmap=%" PRIu64 " inode_bitmap=%" PRIu64
	       " inode_table=%" PRIu64 " data_start=%" PRIu64 " data_blocks=%" PRIu64 "\n",
	       layout.block_bitmap_start, layout.inode_bitmap_start, layout.inode_table_start,
	       layout.data_start, layout.block_count - layout.data_start);
	return 0;
}
