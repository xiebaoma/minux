/*
字节偏移:  0         1024       2048       3072       4096       5120 ...
块号:     [Block 0]  [Block 1]  [Block 2]  [Block 3]  [Block 4]  [Block 5 .. K]   [Block K+1 .. N]
          +----------+----------+----------+----------+----------+----------------+------------------+
          | Boot     | Super-   | Group    | Block    | Inode    | Inode Table    | Data Blocks      |
          | Sector   | block    | Desc     | Bitmap   | Bitmap   | (连续存放所有   | (文件内容、目录   |
          | (保留)   | (总控表) | Table    | (1 块)   | (1 块)   |  ext2 inode)   |  项、间接索引块) |
          +----------+----------+----------+----------+----------+----------------+------------------+
                     |<------------------------------ Block Group 0 ------------------------------->|

*/


#include <minux/block.h>
#include <minux/container_of.h>
#include <minux/errno.h>
#include <minux/ext2.h>
#include <minux/fs.h>
#include <minux/slab.h>
#include <minux/string.h>
#include "ext2_internal.h"

#define EXT2_ROOT_INO 2
#define EXT2_FIRST_INO 11
#define EXT2_DIRECT_BLOCKS 12
#define EXT2_INODE_BLOCKS (EXT2_DIRECT_BLOCKS + 3)
#define EXT2_INODE_BASE_SIZE 128
#define EXT2_WRITE_INODE_SIZE 256
#define EXT2_SUPER_OFFSET 1024U
#define EXT2_GROUP_DESC_SIZE 32
#define EXT2_WRITE_BLOCK_SIZE 1024U
#define EXT2_NAME_MAX 255
#define EXT2_DIRENT_HEADER_SIZE 8
#define TYPE_MASK 0170000
#define TYPE_DIR  0040000
#define TYPE_REG  0100000

/* 字节偏移按 ext2 磁盘格式定义，与宿主架构的对齐无关。 */
enum ext2_super_offset {
	S_INODES = 0, S_BLOCKS = 4, S_FREE_BLOCKS = 12, S_FREE_INODES = 16,
	S_FIRST_DATA_BLOCK = 20,
	S_LOG_BLOCK_SIZE = 24, S_LOG_FRAG_SIZE = 28, S_BLOCKS_PER_GROUP = 32,
	S_INODES_PER_GROUP = 40, S_MAGIC = 56, S_STATE = 58, S_REV = 76,
	S_FIRST_INO = 84, S_INODE_SIZE = 88, S_COMPAT = 92, S_INCOMPAT = 96,
	S_RO_COMPAT = 100,
};

enum ext2_group_offset {
	BG_BLOCK_BITMAP = 0, BG_INODE_BITMAP = 4, BG_INODE_TABLE = 8,
	BG_FREE_BLOCKS = 12, BG_FREE_INODES = 14,
};

enum ext2_inode_offset {
	I_MODE = 0, I_SIZE = 4, I_ATIME = 8, I_CTIME = 12, I_MTIME = 16,
	I_DTIME = 20, I_LINKS = 26, I_BLOCKS = 28, I_FLAGS = 32,
	I_BLOCK = 40, I_FILE_ACL = 104, I_SIZE_HIGH = 108,
};

#define EXT2_FILETYPE 0x2U
#define EXT2_FT_REG_FILE 1
#define EXT2_INDEX_FL 0x1000U
#define EXT2_COMPAT_SUPPORTED 0x38U	/* ext_attr, resize_inode, dir_index */
#define EXT2_RO_SUPPORTED 0x3U		/* sparse_super, large_file */

struct ext2_node {
	struct inode inode;
	struct ext2_fs *fs;
	struct ext2_node *next;
	u64 inode_pos;
	u32 ino, blocks, atime, mtime, ctime, block[EXT2_DIRECT_BLOCKS + 1];
};

/* 磁盘字段允许非对齐，统一按小端解码。 */
static u16 get16(const u8 *p)
{
	return p[0] | (u16)p[1] << 8;
}

static u32 get32(const u8 *p)
{
	return get16(p) | (u32)get16(p + 2) << 16;
}

static void put16(u8 *p, u16 value)
{
	p[0] = value;
	p[1] = value >> 8;
}

static void put32(u8 *p, u32 value)
{
	put16(p, value);
	put16(p + 2, value >> 16);
}

static int disk_bytes(struct block_device *dev, u64 pos, void *dst, size_t count)
{
	u8 sector[BLK_SECTOR_SIZE];
	u8 *p = dst;

	while (count) {
		size_t off = pos % BLK_SECTOR_SIZE;
		size_t n = BLK_SECTOR_SIZE - off;
		int err = blk_read_cached(dev, pos / BLK_SECTOR_SIZE, 1, sector);

		if (err)
			return err;
		if (n > count)
			n = count;
		memcpy(p, sector + off, n);
		pos += n;
		p += n;
		count -= n;
	}
	return 0;
}

int ext2_write_bytes(const struct ext2_fs *fs, u64 pos, const void *src, size_t count)
{
	struct block_device *dev = fs->dev;
	u64 volume_size = (u64)fs->blocks * fs->block_size;
	const u8 *p = src;
	u8 sector_data[BLK_SECTOR_SIZE];

	if (pos > volume_size || count > volume_size - pos || (!src && count))
		return -EINVAL;
	if (fs->write_failed)
		return -EIO;
	if (dev->read_only || !dev->write_sector)
		return -EROFS;

	while (count) {
		u64 sector = pos / BLK_SECTOR_SIZE;
		size_t off = pos % BLK_SECTOR_SIZE;
		size_t n = BLK_SECTOR_SIZE - off;
		const void *data = p;
		int err;

		if (n > count)
			n = count;
		if (n < BLK_SECTOR_SIZE) {
			err = blk_read_cached(dev, sector, 1, sector_data);
			if (err)
				return err;
			memcpy(sector_data + off, p, n);
			data = sector_data;
		}
		err = blk_write(dev, sector, 1, data);
		if (err)
			return err;
		pos += n;
		p += n;
		count -= n;
	}
	return 0;
}

static size_t max_file_size(const struct ext2_fs *fs)
{
	return (EXT2_DIRECT_BLOCKS + fs->block_size / sizeof(u32)) * fs->block_size;
}

//把文件内的逻辑块编号 index，转换成磁盘上的 ext2 数据块编号，写到 *out
static int data_block(const struct ext2_node *node, u32 index, u32 *out)
{
	struct ext2_fs *fs = node->fs;
	u32 block;

	if (index < EXT2_DIRECT_BLOCKS) {
		block = node->block[index];
	} else {
		u8 ptr[4];

		index -= EXT2_DIRECT_BLOCKS;
		if (index >= fs->block_size / sizeof(ptr))
			return -EFBIG;
		block = node->block[EXT2_DIRECT_BLOCKS];
		if (block >= fs->blocks)
			return -EIO;
		if (block) {
			int err = disk_bytes(fs->dev, (u64)block * fs->block_size + index * sizeof(ptr),
					     ptr, sizeof(ptr));
			if (err)
				return err;
			block = get32(ptr);
		}
	}
	if (block >= fs->blocks)
		return -EIO;
	*out = block;
	return 0;
}

/* 调用者将范围限制在 inode.size 以内。普通文件中的洞读作零。 */
static ssize_t ext2_read(const struct inode *inode, size_t offset, void *buf, size_t count)
{
	const struct ext2_node *node = container_of(inode, struct ext2_node, inode);
	struct ext2_fs *fs = node->fs;
	size_t done = 0;

	while (done < count) {
		size_t pos = offset + done;
		size_t within = pos % fs->block_size;
		size_t n = fs->block_size - within;
		u32 block;
		int err = data_block(node, pos / fs->block_size, &block);
		if (err)
			return done ? (ssize_t)done : err;
		if (n > count - done)
			n = count - done;
		if (!block)
			memset((u8 *)buf + done, 0, n);
		else {
			err = disk_bytes(fs->dev, (u64)block * fs->block_size + within,
					 (u8 *)buf + done, n);
			if (err)
				return done ? (ssize_t)done : err;
		}
		done += n;
	}
	return done;
}

static int load_inode(struct ext2_fs *fs, u32 ino, struct inode **out);

static unsigned char ext2_dt(u8 ft)
{
	static const unsigned char map[] = {
		[EXT2_FT_REG_FILE] = DT_REG,
		[2] = DT_DIR,
		[3] = DT_CHR,
		[4] = DT_BLK,
		[5] = DT_FIFO,
		[6] = DT_SOCK,
		[7] = DT_LNK,
	};

	return ft < sizeof(map) ? map[ft] : DT_UNKNOWN;
}

struct ext2_dirent {
	u32 ino;
	u16 rec_len;
	u16 name_len;
	unsigned char type;
	char name[EXT2_NAME_MAX];
};

static int decode_dirent(const struct ext2_fs *fs, const u8 *header, size_t left,
			 struct ext2_dirent *out)
{
	if (left < EXT2_DIRENT_HEADER_SIZE)
		return -EIO;
	u32 ino = get32(header);
	u16 rec = get16(header + 4);
	u16 len = fs->filetype ? header[6] : get16(header + 6);
	if (rec < EXT2_DIRENT_HEADER_SIZE || (rec & 3) || rec > left ||
	    len > EXT2_NAME_MAX || len > rec - EXT2_DIRENT_HEADER_SIZE ||
	    ino > fs->inodes || (ino && !len))
		return -EIO;
	out->ino = ino;
	out->rec_len = rec;
	out->name_len = len;
	out->type = fs->filetype ? ext2_dt(header[7]) : DT_UNKNOWN;
	return 0;
}

/* 跳过已删除的空槽，停在下一条有效目录项起点；到达末尾返回 0，找到返回 1。 */
static int next_dirent(const struct inode *inode, size_t *pos, struct ext2_dirent *out)
{
	struct ext2_node *dir = container_of(inode, struct ext2_node, inode);
	struct ext2_fs *fs = dir->fs;

	while (*pos < inode->size) {
		u8 header[EXT2_DIRENT_HEADER_SIZE];
		size_t left = fs->block_size - *pos % fs->block_size;

		if (left > inode->size - *pos)
			left = inode->size - *pos;
		if (left < sizeof(header))
			return -EIO;
		ssize_t n = ext2_read(inode, *pos, header, sizeof(header));
		if (n != sizeof(header))
			return n < 0 ? (int)n : -EIO;
		int err = decode_dirent(fs, header, left, out);
		if (err)
			return err;
		if (!out->ino) {
			*pos += out->rec_len;
			continue;
		}
		n = ext2_read(inode, *pos + sizeof(header), out->name, out->name_len);
		if (n != (ssize_t)out->name_len)
			return n < 0 ? (int)n : -EIO;
		return 1;
	}
	return 0;
}

static int ext2_lookup(const struct inode *inode, const char *name, size_t len, struct inode **out)
{
	struct ext2_node *dir = container_of(inode, struct ext2_node, inode);
	struct ext2_dirent de;
	size_t pos = 0;
	int rc;

	while ((rc = next_dirent(inode, &pos, &de)) > 0) {
		if (de.name_len == len && !memcmp(name, de.name, len))
			return load_inode(dir->fs, de.ino, out);
		pos += de.rec_len;
	}
	return rc < 0 ? rc : -ENOENT;
}

static int ext2_iterate(const struct inode *inode, struct dir_context *ctx)
{
	struct ext2_dirent de;
	int rc;

	while ((rc = next_dirent(inode, &ctx->pos, &de)) > 0) {
		if (!ctx->actor(ctx, de.name, de.name_len, ctx->pos + de.rec_len,
				de.ino, de.type))
			return 0;
		ctx->pos += de.rec_len;
	}
	return rc;
}

static u64 group_desc_offset(const struct ext2_fs *fs, u32 group)
{
	return (u64)(fs->first_block + 1) * fs->block_size + (u64)group * EXT2_GROUP_DESC_SIZE;
}

static int inode_offset(struct ext2_fs *fs, u32 ino, u64 *pos)
{
	u32 group = (ino - 1) / fs->inodes_per_group;
	u32 index = (ino - 1) % fs->inodes_per_group;
	u64 desc = group_desc_offset(fs, group);
	u8 ptr[4];
	int err = disk_bytes(fs->dev, desc + BG_INODE_TABLE, ptr, sizeof(ptr));
	if (err)
		return err;
	u32 table = get32(ptr);
	u64 start = fs->first_block + (u64)group * fs->blocks_per_group;
	u64 end = start + fs->blocks_per_group;
	if (end > fs->blocks)
		end = fs->blocks;
	u64 bytes = (u64)fs->inodes_per_group * fs->inode_size;
	if (!table || table < start || table >= end || bytes > (end - table) * fs->block_size)
		return -EIO;
	*pos = (u64)table * fs->block_size + (u64)index * fs->inode_size;
	return 0;
}

static ssize_t ext2_write(struct inode *inode, size_t offset, const void *buf, size_t count);
static int ext2_truncate(struct inode *inode);
static int ext2_create(struct inode *parent, const char *name, size_t len, struct inode **out);

static void ext2_getattr(const struct inode *inode, struct minux_stat *out)
{
	const struct ext2_node *node = container_of(inode, struct ext2_node, inode);

	out->st_blksize = (int)node->fs->block_size;
	out->st_blocks = node->blocks;
	out->st_atime = node->atime;
	out->st_mtime = node->mtime;
	out->st_ctime = node->ctime;
}

static void cache_inode(struct ext2_fs *fs, struct ext2_node *node, u32 ino, u64 pos, const u8 *raw)
{
	node->ino = ino;
	node->fs = fs;
	node->inode_pos = pos;
	node->blocks = get32(raw + I_BLOCKS);
	node->atime = get32(raw + I_ATIME);
	node->mtime = get32(raw + I_MTIME);
	node->ctime = get32(raw + I_CTIME);
	node->inode.ino = ino;
	node->inode.mode = get16(raw + I_MODE);
	node->inode.nlink = get16(raw + I_LINKS);
	node->inode.size = get32(raw + I_SIZE);
	node->inode.getattr = ext2_getattr;
	if ((node->inode.mode & TYPE_MASK) == TYPE_DIR) {
		node->inode.lookup = ext2_lookup;
		node->inode.iterate = ext2_iterate;
		if (fs->writable && !(get32(raw + I_FLAGS) & EXT2_INDEX_FL))
			node->inode.create = ext2_create;
	} else {
		node->inode.read = ext2_read;
		if (fs->writable) {
			node->inode.write = ext2_write;
			node->inode.truncate = ext2_truncate;
		}
	}
	for (unsigned int i = 0; i <= EXT2_DIRECT_BLOCKS; i++)
		node->block[i] = get32(raw + I_BLOCK + i * sizeof(u32));
	node->next = fs->nodes;
	fs->nodes = node;
}

static int load_inode(struct ext2_fs *fs, u32 ino, struct inode **out)
{
	u8 raw[EXT2_INODE_BASE_SIZE];
	u64 pos;

	for (struct ext2_node *n = fs->nodes; n; n = n->next) {
		if (n->ino == ino) {
			*out = &n->inode;
			return 0;
		}
	}
	int err = inode_offset(fs, ino, &pos);
	if (!err)
		err = disk_bytes(fs->dev, pos, raw, sizeof(raw));
	if (err)
		return err;
	u16 mode = get16(raw + I_MODE);
	u16 type = mode & TYPE_MASK;
	u32 size = get32(raw + I_SIZE);
	if (type != TYPE_DIR && type != TYPE_REG)
		return -ENOTSUP;
	if (!get16(raw + I_LINKS) || get32(raw + I_DTIME))
		return -EIO;
	if ((type == TYPE_REG && get32(raw + I_SIZE_HIGH)) || size > max_file_size(fs))
		return -EFBIG;
	if (type == TYPE_DIR && (!size || size % fs->block_size))
		return -EIO;
	struct ext2_node *node = kzalloc(sizeof(*node));
	if (!node)
		return -ENOMEM;
	cache_inode(fs, node, ino, pos, raw);
	*out = &node->inode;
	return 0;
}

int ext2_read_super(struct ext2_fs *fs)
{
	u8 s[104];
	int err = disk_bytes(fs->dev, EXT2_SUPER_OFFSET, s, sizeof(s));
	if (err)
		return err;
	if (get16(s + S_MAGIC) != 0xef53)
		return -EINVAL;
	u32 rev = get32(s + S_REV), shift = get32(s + S_LOG_BLOCK_SIZE);
	if (rev > 1 || shift > 2 || get32(s + S_LOG_FRAG_SIZE) != shift)
		return -ENOTSUP;
	if (get16(s + S_STATE) != 1)
		return -EIO;
	u32 compat = get32(s + S_COMPAT), incompat = get32(s + S_INCOMPAT);
	u32 ro_compat = get32(s + S_RO_COMPAT);
	if (rev && ((compat & ~EXT2_COMPAT_SUPPORTED) || (incompat & ~EXT2_FILETYPE) ||
		    (ro_compat & ~EXT2_RO_SUPPORTED)))
		return -ENOTSUP;
	fs->filetype = rev && (incompat & EXT2_FILETYPE);
	fs->block_size = 1024U << shift;
	fs->inode_size = rev ? get16(s + S_INODE_SIZE) : EXT2_INODE_BASE_SIZE;
	fs->first_ino = rev ? get32(s + S_FIRST_INO) : EXT2_FIRST_INO;
	fs->inodes = get32(s + S_INODES);
	fs->blocks = get32(s + S_BLOCKS);
	fs->first_block = get32(s + S_FIRST_DATA_BLOCK);
	fs->blocks_per_group = get32(s + S_BLOCKS_PER_GROUP);
	fs->inodes_per_group = get32(s + S_INODES_PER_GROUP);
	if (fs->inodes < EXT2_ROOT_INO || fs->first_block != (shift == 0) ||
	    fs->blocks <= fs->first_block + 1 ||
	    (u64)fs->blocks * (fs->block_size / BLK_SECTOR_SIZE) > fs->dev->sectors ||
	    !fs->blocks_per_group || fs->blocks_per_group > fs->block_size * 8 ||
	    !fs->inodes_per_group || fs->inodes_per_group > fs->block_size * 8 ||
	    fs->inode_size < EXT2_INODE_BASE_SIZE || fs->inode_size > fs->block_size ||
	    (fs->inode_size & (fs->inode_size - 1)))
		return -EIO;
	u32 groups = 1 + (fs->blocks - fs->first_block - 1) / fs->blocks_per_group;
	if (1 + (fs->inodes - 1) / fs->inodes_per_group != groups ||
	    (u64)groups * EXT2_GROUP_DESC_SIZE > (u64)(fs->blocks - fs->first_block - 1) * fs->block_size)
		return -EIO;
	fs->writable = rev == 1 && fs->block_size == EXT2_WRITE_BLOCK_SIZE &&
		       fs->inode_size == EXT2_WRITE_INODE_SIZE && groups == 1 &&
		       !compat && incompat == EXT2_FILETYPE && !ro_compat &&
		       !fs->dev->read_only && fs->dev->write_sector;
	return 0;
}

struct ext2_alloc_bitmap {
	u64 offset, group_count_pos, super_count_pos;
	u32 first, end, first_usable;
	u32 block_bitmap, inode_bitmap, inode_table, table_end;
	u16 free_count;
};

static size_t alloc_bitmap_size(const struct ext2_alloc_bitmap *map)
{
	return (map->end - map->first + 7) / 8;
}

static int read_alloc_bitmap(struct ext2_fs *fs, bool inode, struct ext2_alloc_bitmap *map,
			     u8 bits[EXT2_WRITE_BLOCK_SIZE])
{
	u8 desc[EXT2_GROUP_DESC_SIZE], super_count[4];
	u64 desc_pos = group_desc_offset(fs, 0);

	if (!fs->writable)
		return -EROFS;
	if (fs->write_failed)
		return -EIO;
	int err = disk_bytes(fs->dev, desc_pos, desc, sizeof(desc));
	if (err)
		return err;

	u32 block_bitmap = get32(desc + BG_BLOCK_BITMAP);
	u32 inode_bitmap = get32(desc + BG_INODE_BITMAP);
	u32 table = get32(desc + BG_INODE_TABLE);
	u32 first_after_gdt = fs->first_block + 2;
	u32 table_bytes = fs->inodes_per_group * fs->inode_size;
	u64 table_end = (u64)table + (table_bytes + fs->block_size - 1) / fs->block_size;
	if (block_bitmap < first_after_gdt || block_bitmap >= fs->blocks ||
	    inode_bitmap < first_after_gdt || inode_bitmap >= fs->blocks ||
	    table < first_after_gdt || table_end > fs->blocks || block_bitmap == inode_bitmap ||
	    (block_bitmap >= table && block_bitmap < table_end) ||
	    (inode_bitmap >= table && inode_bitmap < table_end) ||
	    fs->first_ino < EXT2_FIRST_INO || fs->first_ino > fs->inodes + 1)
		return -EIO;

	size_t group_field = inode ? BG_FREE_INODES : BG_FREE_BLOCKS;
	*map = (struct ext2_alloc_bitmap){
		.offset = (u64)(inode ? inode_bitmap : block_bitmap) * fs->block_size,
		.group_count_pos = desc_pos + group_field,
		.super_count_pos = EXT2_SUPER_OFFSET + (inode ? S_FREE_INODES : S_FREE_BLOCKS),
		.first = inode ? 1 : fs->first_block,
		.end = inode ? fs->inodes + 1 : fs->blocks,
		.first_usable = inode ? fs->first_ino : first_after_gdt,
		.block_bitmap = block_bitmap,
		.inode_bitmap = inode_bitmap,
		.inode_table = table,
		.table_end = table_end,
		.free_count = get16(desc + group_field),
	};
	err = disk_bytes(fs->dev, map->super_count_pos, super_count, sizeof(super_count));
	if (err)
		return err;
	if (get32(super_count) != map->free_count)
		return -EIO;
	return disk_bytes(fs->dev, map->offset, bits, alloc_bitmap_size(map));
}

static bool alloc_reserved(const struct ext2_alloc_bitmap *map, bool inode, u32 nr)
{
	return nr < map->first_usable ||
	       (!inode && (nr == map->block_bitmap || nr == map->inode_bitmap ||
			   (nr >= map->inode_table && nr < map->table_end)));
}

static int check_alloc_bitmap(const struct ext2_alloc_bitmap *map, bool inode, const u8 *bits,
			      u32 *first_free)
{
	u32 first = 0, free_count = 0;

	for (u32 nr = map->first; nr < map->end; nr++) {
		u32 bit = nr - map->first;
		if (bits[bit / 8] & (1U << (bit % 8)))
			continue;
		if (alloc_reserved(map, inode, nr))
			return -EIO;
		if (!free_count)
			first = nr;
		free_count++;
	}
	if (free_count != map->free_count)
		return -EIO;
	if (first_free)
		*first_free = first;
	return 0;
}

static int write_alloc_bitmap(struct ext2_fs *fs, const struct ext2_alloc_bitmap *map,
			      size_t offset, const u8 *before, const u8 *after,
			      size_t len, u16 free_after)
{
	u8 group_before[2], group_after[2], super_before[4], super_after[4];
	const struct {
		u64 pos;
		size_t len;
		const u8 *before, *after;
	} changes[] = {
		{ map->offset + offset, len, before, after },
		{ map->group_count_pos, sizeof(group_before), group_before, group_after },
		{ map->super_count_pos, sizeof(super_before), super_before, super_after },
	};

	put16(group_before, map->free_count);
	put16(group_after, free_after);
	put32(super_before, map->free_count);
	put32(super_after, free_after);
	for (size_t i = 0; i < sizeof(changes) / sizeof(changes[0]); i++) {
		int err = ext2_write_bytes(fs, changes[i].pos, changes[i].after, changes[i].len);
		if (!err)
			continue;
		/* 后端可能已改写报错的扇区，也要恢复该字段。 */
		bool rollback_failed = false;
		for (size_t remaining = i + 1; remaining; remaining--) {
			size_t undo = remaining - 1;
			if (ext2_write_bytes(fs, changes[undo].pos, changes[undo].before, changes[undo].len))
				rollback_failed = true;
		}
		if (rollback_failed)
			fs->write_failed = true;
		return err;
	}
	return 0;
}

static int change_allocation(struct ext2_fs *fs, bool inode, bool allocate, u32 *number)
{
	struct ext2_alloc_bitmap map;
	u8 bits[EXT2_WRITE_BLOCK_SIZE];
	int err = read_alloc_bitmap(fs, inode, &map, bits);

	if (err)
		return err;
	if (!allocate && (*number >= map.end || alloc_reserved(&map, inode, *number)))
		return -EINVAL;

	u32 first_free;
	err = check_alloc_bitmap(&map, inode, bits, &first_free);
	if (err)
		return err;
	if (allocate && !first_free)
		return -ENOSPC;

	u32 nr = allocate ? first_free : *number;
	u32 bit = nr - map.first;
	u8 mask = 1U << (bit % 8);
	u8 byte = bits[bit / 8];
	if (!allocate && !(byte & mask))
		return -EINVAL;
	u8 updated = allocate ? byte | mask : byte & ~mask;
	u16 free_after = allocate ? map.free_count - 1 : map.free_count + 1;
	err = write_alloc_bitmap(fs, &map, bit / 8, &byte, &updated, 1, free_after);
	if (!err && allocate)
		*number = nr;
	return err;
}

int ext2_alloc_block(struct ext2_fs *fs, u32 *out)
{
	return change_allocation(fs, false, true, out);
}

int ext2_free_block(struct ext2_fs *fs, u32 block)
{
	return change_allocation(fs, false, false, &block);
}

int ext2_alloc_inode(struct ext2_fs *fs, u32 *out)
{
	return change_allocation(fs, true, true, out);
}

int ext2_free_inode(struct ext2_fs *fs, u32 ino)
{
	return change_allocation(fs, true, false, &ino);
}

static int allocated_block_bit(const struct ext2_alloc_bitmap *map, const u8 *bits, u32 block)
{
	if (block >= map->end || alloc_reserved(map, false, block))
		return -EIO;
	u32 bit = block - map->first;
	return (bits[bit / 8] & (1U << (bit % 8))) ? (int)bit : -EIO;
}

static int check_allocated_block(struct ext2_fs *fs, u32 block)
{
	struct ext2_alloc_bitmap map;
	u8 bits[EXT2_WRITE_BLOCK_SIZE];
	int err = read_alloc_bitmap(fs, false, &map, bits);

	if (err)
		return err;
	int bit = allocated_block_bit(&map, bits, block);
	return bit < 0 ? bit : 0;
}

static int check_file_data_block(const struct ext2_node *node, u32 block)
{
	if (!block || block == node->block[EXT2_DIRECT_BLOCKS])
		return -EIO;
	return check_allocated_block(node->fs, block);
}

static int write_allocated_block(struct ext2_node *node, u32 block, size_t within,
				 const void *buf, size_t count)
{
	struct ext2_fs *fs = node->fs;
	int err = check_file_data_block(node, block);
	if (err)
		return err;
	return ext2_write_bytes(fs, (u64)block * fs->block_size + within, buf, count);
}

static int zero_write_gap(struct ext2_node *node, size_t end)
{
	struct ext2_fs *fs = node->fs;
	const u8 zero[EXT2_WRITE_BLOCK_SIZE] = { 0 };
	size_t pos = node->inode.size;

	/* 洞本身读作零。已分配块里超出旧 EOF 的字节需要清零。 */
	while (pos < end) {
		size_t within = pos % fs->block_size;
		size_t n = fs->block_size - within;
		u32 block;
		int err = data_block(node, pos / fs->block_size, &block);

		if (n > end - pos)
			n = end - pos;
		if (!err && block)
			err = write_allocated_block(node, block, within, zero, n);
		if (err)
			return err;
		pos += n;
	}
	return 0;
}

static void restore_bytes(struct ext2_fs *fs, u64 pos, const void *buf, size_t count)
{
	if (!fs->write_failed && ext2_write_bytes(fs, pos, buf, count))
		fs->write_failed = true;
}

static int update_file_inode(struct ext2_node *node, size_t end, u32 slot,
			     u32 pointer, u32 blocks_added)
{
	struct ext2_fs *fs = node->fs;
	size_t size = end > node->inode.size ? end : node->inode.size;
	u8 before[EXT2_INODE_BASE_SIZE], raw[EXT2_INODE_BASE_SIZE];
	int err = disk_bytes(fs->dev, node->inode_pos, before, sizeof(before));

	if (err)
		return err;
	memcpy(raw, before, sizeof(raw));
	put32(raw + I_SIZE, size);
	if (blocks_added) {
		u32 sectors = get32(raw + I_BLOCKS);
		u32 sectors_per_block = fs->block_size / BLK_SECTOR_SIZE;
		u32 added_sectors = blocks_added * sectors_per_block;

		if ((u64)sectors + added_sectors > (u64)fs->blocks * sectors_per_block)
			return -EIO;
		put32(raw + I_BLOCKS, sectors + added_sectors);
	}
	if (pointer)
		put32(raw + I_BLOCK + slot * sizeof(u32), pointer);

	/* 可写格式的 256 字节 inode 记录落在单个扇区内。 */
	err = ext2_write_bytes(fs, node->inode_pos, raw, sizeof(raw));
	if (err) {
		restore_bytes(fs, node->inode_pos, before, sizeof(before));
		return err;
	}
	if (pointer)
		node->block[slot] = pointer;
	node->blocks = get32(raw + I_BLOCKS);
	node->inode.size = size;
	return 0;
}

static int write_initialized_block(struct ext2_fs *fs, u32 block, size_t within,
				    const void *buf, size_t count)
{
	u8 data[EXT2_WRITE_BLOCK_SIZE] = { 0 };

	memcpy(data + within, buf, count);
	return ext2_write_bytes(fs, (u64)block * fs->block_size, data, fs->block_size);
}

/* 只有确认盘上没有引用新块时，才可以归还该块。 */
static void release_failed_block(struct ext2_fs *fs, u32 block)
{
	if (!fs->write_failed && ext2_free_block(fs, block))
		fs->write_failed = true;
}

static int link_indirect_block(struct ext2_node *node, u32 index, u32 block, size_t end)
{
	struct ext2_fs *fs = node->fs;
	u32 table = node->block[EXT2_DIRECT_BLOCKS];
	u8 ptr[sizeof(u32)];
	size_t within = (index - EXT2_DIRECT_BLOCKS) * sizeof(ptr);

	put32(ptr, block);
	if (!table) {
		int err = ext2_alloc_block(fs, &table);
		if (err)
			return err;
		err = write_initialized_block(fs, table, within, ptr, sizeof(ptr));
		if (!err)
			err = update_file_inode(node, end, EXT2_DIRECT_BLOCKS, table, 2);
		if (err)
			release_failed_block(fs, table);
		return err;
	}

	u64 pos = (u64)table * fs->block_size + within;
	int err = ext2_write_bytes(fs, pos, ptr, sizeof(ptr));
	if (!err)
		err = update_file_inode(node, end, 0, 0, 1);
	if (err) {
		const u8 zero[sizeof(ptr)] = { 0 };

		/* 持有 VFS 锁时，调用者查到的空表项仍是原值。 */
		restore_bytes(fs, pos, zero, sizeof(zero));
	}
	return err;
}

static int write_new_file_block(struct ext2_node *node, u32 index, size_t within,
				const void *buf, size_t count)
{
	struct ext2_fs *fs = node->fs;
	u32 block;
	int err = ext2_alloc_block(fs, &block);

	if (err)
		return err;
	err = write_initialized_block(fs, block, within, buf, count);
	if (!err) {
		size_t end = (size_t)index * fs->block_size + within + count;

		if (index < EXT2_DIRECT_BLOCKS)
			err = update_file_inode(node, end, index, block, 1);
		else
			err = link_indirect_block(node, index, block, end);
	}
	if (err)
		release_failed_block(fs, block);
	return err;
}

struct ext2_dir_slot {
	u32 block;
	size_t offset, rec_len, used;
};

static size_t dirent_size(size_t len)
{
	return (EXT2_DIRENT_HEADER_SIZE + len + 3) & ~3UL;
}

static int find_dir_slot(struct ext2_node *dir, size_t len, struct ext2_dir_slot *slot,
			 u8 before[EXT2_WRITE_BLOCK_SIZE])
{
	struct ext2_fs *fs = dir->fs;
	u32 table = dir->block[EXT2_DIRECT_BLOCKS];
	size_t need = dirent_size(len);

	if (table) {
		int err = check_allocated_block(fs, table);

		if (err)
			return err;
	}
	for (size_t pos = 0; pos < dir->inode.size; pos += fs->block_size) {
		u32 block;
		int err = data_block(dir, pos / fs->block_size, &block);

		if (!err)
			err = check_file_data_block(dir, block);
		if (!err)
			err = disk_bytes(fs->dev, (u64)block * fs->block_size, before, fs->block_size);
		if (err)
			return err;
		for (size_t offset = 0; offset < fs->block_size;) {
			struct ext2_dirent ent;

			err = decode_dirent(fs, before + offset, fs->block_size - offset, &ent);
			if (err)
				return err;
			size_t used = ent.ino ? dirent_size(ent.name_len) : 0;
			if (ent.rec_len - used >= need) {
				*slot = (struct ext2_dir_slot){ block, offset, ent.rec_len, used };
				return 0;
			}
			offset += ent.rec_len;
		}
	}

	if (dir->inode.size >= max_file_size(fs))
		return -EFBIG;
	u32 block;
	int err = data_block(dir, dir->inode.size / fs->block_size, &block);
	if (err)
		return err;
	if (block)
		return -EIO;
	*slot = (struct ext2_dir_slot){ .rec_len = fs->block_size };
	return 0;
}

static int insert_dirent(struct ext2_node *dir, const struct ext2_dir_slot *slot,
			  const u8 *before, u32 ino, const char *name, size_t len)
{
	struct ext2_fs *fs = dir->fs;
	u8 data[EXT2_WRITE_BLOCK_SIZE];
	u8 *record = data + slot->offset;
	size_t rec_len = slot->rec_len - slot->used;

	if (slot->block)
		memcpy(data, before, fs->block_size);
	if (slot->used)
		put16(record + 4, slot->used);
	record += slot->used;
	memset(record, 0, rec_len);
	put32(record, ino);
	put16(record + 4, rec_len);
	record[6] = len;
	record[7] = EXT2_FT_REG_FILE;
	memcpy(record + EXT2_DIRENT_HEADER_SIZE, name, len);

	if (!slot->block)
		return write_new_file_block(dir, dir->inode.size / fs->block_size, 0, data, fs->block_size);
	u64 pos = (u64)slot->block * fs->block_size;
	int err = ext2_write_bytes(fs, pos, data, fs->block_size);
	if (err)
		restore_bytes(fs, pos, before, fs->block_size);
	return err;
}

static int ext2_create(struct inode *parent, const char *name, size_t len, struct inode **out)
{
	struct ext2_node *dir = container_of(parent, struct ext2_node, inode);
	struct ext2_fs *fs = dir->fs;
	struct ext2_dir_slot slot;
	u8 before_dir[EXT2_WRITE_BLOCK_SIZE];
	u8 before_inode[EXT2_WRITE_INODE_SIZE], raw[EXT2_WRITE_INODE_SIZE] = { 0 };
	u32 ino;
	u64 pos;

	if (fs->write_failed)
		return -EIO;
	if (!len || len > EXT2_NAME_MAX)
		return -EINVAL;
	int err = find_dir_slot(dir, len, &slot, before_dir);
	if (err)
		return err;
	struct ext2_node *node = kzalloc(sizeof(*node));
	if (!node)
		return -ENOMEM;
	err = ext2_alloc_inode(fs, &ino);
	if (err)
		goto free_node;
	err = inode_offset(fs, ino, &pos);
	if (!err)
		err = disk_bytes(fs->dev, pos, before_inode, sizeof(before_inode));
	if (err)
		goto free_inode;

	put16(raw + I_MODE, TYPE_REG | 0644);
	put16(raw + I_LINKS, 1);
	err = ext2_write_bytes(fs, pos, raw, sizeof(raw));
	if (!err)
		err = insert_dirent(dir, &slot, before_dir, ino, name, len);
	if (err) {
		restore_bytes(fs, pos, before_inode, sizeof(before_inode));
		goto free_inode;
	}
	cache_inode(fs, node, ino, pos, raw);
	*out = &node->inode;
	return 0;

free_inode:
	if (!fs->write_failed && ext2_free_inode(fs, ino))
		fs->write_failed = true;
free_node:
	kfree(node);
	return err;
}

static ssize_t ext2_write(struct inode *inode, size_t offset, const void *buf, size_t count)
{
	struct ext2_node *node = container_of(inode, struct ext2_node, inode);
	struct ext2_fs *fs = node->fs;
	size_t limit = max_file_size(fs);
	size_t done = 0;

	if (!count)
		return 0;
	if (!fs->writable)
		return -EROFS;
	if (fs->write_failed)
		return -EIO;
	if (offset >= limit)
		return -EFBIG;
	if (count > limit - offset)
		count = limit - offset;
	u32 table = node->block[EXT2_DIRECT_BLOCKS];
	if (table && offset + count > EXT2_DIRECT_BLOCKS * fs->block_size) {
		int err = check_allocated_block(fs, table);

		if (err)
			return err;
	}
	if (offset > inode->size) {
		int err = zero_write_gap(node, offset);

		if (err)
			return err;
	}

	while (done < count) {
		size_t pos = offset + done;
		u32 index = pos / fs->block_size;
		size_t within = pos % fs->block_size;
		size_t n = fs->block_size - within;
		const u8 *src = (const u8 *)buf + done;
		u32 block;
		int err = data_block(node, index, &block);

		if (err)
			return done ? (ssize_t)done : err;
		if (n > count - done)
			n = count - done;
		if (!block) {
			err = write_new_file_block(node, index, within, src, n);
		} else {
			/* 分开提交已可见的数据和延长文件的部分，保留已完成的写入量。 */
			size_t sector_left = BLK_SECTOR_SIZE - within % BLK_SECTOR_SIZE;

			if (n > sector_left)
				n = sector_left;
			if (pos < inode->size && n > inode->size - pos)
				n = inode->size - pos;
			err = write_allocated_block(node, block, within, src, n);
			if (!err && pos + n > inode->size)
				err = update_file_inode(node, pos + n, 0, 0, 0);
		}
		if (err)
			return done ? (ssize_t)done : err;
		done += n;
	}
	return done;
}

/* 在位图副本上清位，同一个块出现两次时会在第二次校验失败。 */
static int stage_block_release(const struct ext2_alloc_bitmap *map, u8 *bits,
			       const u8 *pointers, size_t len)
{
	int released = 0;

	for (size_t off = 0; off < len; off += sizeof(u32)) {
		u32 block = get32(pointers + off);
		if (!block)
			continue;
		int bit = allocated_block_bit(map, bits, block);
		if (bit < 0)
			return bit;
		bits[bit / 8] &= ~(1U << (bit % 8));
		released++;
	}
	return released;
}

static int ext2_truncate(struct inode *inode)
{
	struct ext2_node *node = container_of(inode, struct ext2_node, inode);
	struct ext2_fs *fs = node->fs;
	struct ext2_alloc_bitmap map;
	u8 before[EXT2_INODE_BASE_SIZE], raw[EXT2_INODE_BASE_SIZE];
	u8 old_bits[EXT2_WRITE_BLOCK_SIZE], bits[EXT2_WRITE_BLOCK_SIZE];

	if (fs->write_failed)
		return -EIO;
	int err = disk_bytes(fs->dev, node->inode_pos, before, sizeof(before));
	if (err)
		return err;
	if (get32(before + I_BLOCK + sizeof(node->block)) ||
	    get32(before + I_BLOCK + sizeof(node->block) + sizeof(u32)) ||
	    get32(before + I_FILE_ACL))
		return -ENOTSUP;
	err = read_alloc_bitmap(fs, false, &map, old_bits);
	if (!err)
		err = check_alloc_bitmap(&map, false, old_bits, NULL);
	if (err)
		return err;

	size_t bitmap_size = alloc_bitmap_size(&map);
	memcpy(bits, old_bits, bitmap_size);
	int released = stage_block_release(&map, bits, before + I_BLOCK, sizeof(node->block));
	if (released < 0)
		return released;
	u32 table = get32(before + I_BLOCK + EXT2_DIRECT_BLOCKS * sizeof(u32));
	if (table) {
		u8 indirect[EXT2_WRITE_BLOCK_SIZE];

		err = disk_bytes(fs->dev, (u64)table * fs->block_size, indirect, fs->block_size);
		if (err)
			return err;
		int data_blocks = stage_block_release(&map, bits, indirect, fs->block_size);
		if (data_blocks < 0)
			return data_blocks;
		released += data_blocks;
	}
	if (get32(before + I_BLOCKS) != (u32)released * (fs->block_size / BLK_SECTOR_SIZE))
		return -EIO;
	if (!inode->size && !released)
		return 0;

	memcpy(raw, before, sizeof(raw));
	put32(raw + I_SIZE, 0);
	put32(raw + I_SIZE_HIGH, 0);
	put32(raw + I_BLOCKS, 0);
	memset(raw + I_BLOCK, 0, EXT2_INODE_BLOCKS * sizeof(u32));
	/* 先移除磁盘上的引用，再归还这些块。 */
	err = ext2_write_bytes(fs, node->inode_pos, raw, sizeof(raw));
	if (err) {
		restore_bytes(fs, node->inode_pos, before, sizeof(before));
		return err;
	}
	if (released) {
		err = write_alloc_bitmap(fs, &map, 0, old_bits, bits, bitmap_size, map.free_count + released);
		if (err) {
			/* 位图恢复失败时保留已清空的 inode，避免重新引用已释放的块。 */
			restore_bytes(fs, node->inode_pos, before, sizeof(before));
			if (!fs->write_failed)
				return err;
		}
	}
	memset(node->block, 0, sizeof(node->block));
	node->blocks = 0;
	inode->size = 0;
	return err;
}

static void free_fs(struct ext2_fs *fs)
{
	while (fs->nodes) {
		struct ext2_node *n = fs->nodes;
		fs->nodes = n->next;
		kfree(n);
	}
	kfree(fs);
}

int ext2_mount(struct block_device *dev, struct inode **out)
{
	struct inode *root;
	struct ext2_fs *fs = kzalloc(sizeof(*fs));
	if (!fs)
		return -ENOMEM;
	fs->dev = dev;
	int err = ext2_read_super(fs);
	if (!err)
		err = load_inode(fs, EXT2_ROOT_INO, &root);
	if (!err && !root->lookup)
		err = -EIO;
	if (err)
		free_fs(fs);
	else
		*out = root;
	return err;
}

void ext2_destroy(struct inode *root)
{
	free_fs(container_of(root, struct ext2_node, inode)->fs);
}
