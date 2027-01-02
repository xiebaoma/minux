/* MXFS v1 磁盘格式，内核和宿主机 mkfs.mxfs 共用。 */
#ifndef _MINUX_MXFS_FORMAT_H
#define _MINUX_MXFS_FORMAT_H

#if __STDC_HOSTED__
#include <stdbool.h>
#include <stdint.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;
#else
#include <minux/types.h>
#endif

#define MXFS_MAGIC             0x5346584dU  /* "MXFS" */
#define MXFS_EXTENT_MAGIC      0x5845584dU  /* "MXEX" */
#define MXFS_VERSION           1U
#define MXFS_BLOCK_SIZE        4096U
#define MXFS_INODE_SIZE        256U
#define MXFS_ROOT_INO          1U
#define MXFS_BITS_PER_BLOCK    (MXFS_BLOCK_SIZE * 8)
#define MXFS_INODES_PER_BLOCK  (MXFS_BLOCK_SIZE / MXFS_INODE_SIZE)

/* 与 Linux/Minux stat.h 一致的文件类型与权限位，当前仅持久化普通文件和目录。 */
#define MXFS_MODE_TYPE         0170000U
#define MXFS_MODE_DIR          0040000U
#define MXFS_MODE_REG          0100000U
#define MXFS_MODE_PERM         0007777U
#define MXFS_MODE_ALL          (MXFS_MODE_TYPE | MXFS_MODE_PERM)
#define MXFS_ROOT_MODE         (MXFS_MODE_DIR | 0755U)
#define MXFS_ROOT_NLINK        2U

#define MXFS_NSEC_MAX          1000000000U

#define MXFS_EXTENT_HEADER_SIZE 16U
#define MXFS_EXTENT_ENTRY_SIZE  16U
#define MXFS_EXTENT_ROOT_BYTES  128U
#define MXFS_EXTENT_ROOT_MAX    ((MXFS_EXTENT_ROOT_BYTES - MXFS_EXTENT_HEADER_SIZE) / MXFS_EXTENT_ENTRY_SIZE)
#define MXFS_EXTENT_NODE_MAX    ((MXFS_BLOCK_SIZE - MXFS_EXTENT_HEADER_SIZE) / MXFS_EXTENT_ENTRY_SIZE)
#define MXFS_EXTENT_MAX_DEPTH   1U

/* 目录块由一系列不跨块的小端变长记录组成，ino 为零表示空闲。 */
#define MXFS_NAME_MAX 255U
#define MXFS_DIR_ALIGN 8U
#define MXFS_DIR_MIN 16U
enum {
	MXFS_DE_INO = 0,
	MXFS_DE_REC_LEN = 8,
	MXFS_DE_NAME_LEN = 10,
	MXFS_DE_TYPE = 11,
	MXFS_DE_NAME = 12,
};

/* Block 0 内的字节偏移。前四项为小端 u32，其后为小端 u64。 */
enum {
	MXFS_SB_MAGIC              = 0,
	MXFS_SB_VERSION            = 4,
	MXFS_SB_BLOCK_SIZE         = 8,
	MXFS_SB_INODE_SIZE         = 12,
	MXFS_SB_BLOCK_COUNT        = 16,
	MXFS_SB_INODE_COUNT        = 24,
	MXFS_SB_BLOCK_BITMAP_START = 32,
	MXFS_SB_INODE_BITMAP_START = 40,
	MXFS_SB_INODE_TABLE_START  = 48,
	MXFS_SB_DATA_START         = 56,
	MXFS_SB_ROOT_INO           = 64,
	MXFS_SB_RESERVED           = 72,
};

/* 256 B 磁盘 inode 内的固定字节偏移（小端编码，编号由表项位置隐含确定）。 */
enum {
	MXFS_INO_MODE         = 0,
	MXFS_INO_NLINK        = 4,
	MXFS_INO_UID          = 8,
	MXFS_INO_GID          = 12,
	MXFS_INO_SIZE         = 16,
	MXFS_INO_BLOCKS       = 24,
	MXFS_INO_ATIME        = 32,
	MXFS_INO_MTIME        = 48,
	MXFS_INO_CTIME        = 64,
	MXFS_INO_BTIME        = 80,
	MXFS_INO_FLAGS        = 96,
	MXFS_INO_GENERATION   = 100,
	MXFS_INO_RESERVED     = 104,
	MXFS_INO_RESERVED_LEN = 24,
	MXFS_INO_EXTENT_ROOT  = 128,
};

/* 16 B 时间戳内的字节偏移。 */
enum {
	MXFS_TS_SEC      = 0,
	MXFS_TS_NSEC     = 8,
	MXFS_TS_RESERVED = 12,
	MXFS_TS_SIZE     = 16,
};

/* 16 B Extent Header、Extent 及 Extent Index 内的字节偏移。 */
enum {
	MXFS_EH_MAGIC    = 0,
	MXFS_EH_ENTRIES  = 4,
	MXFS_EH_DEPTH    = 6,
	MXFS_EH_FLAGS    = 8,
	MXFS_EH_RESERVED = 12,
};

enum {
	MXFS_EX_LOGICAL  = 0,
	MXFS_EX_LENGTH   = 4,
	MXFS_EX_PHYSICAL = 8,
};

enum {
	MXFS_EI_LOGICAL  = 0,
	MXFS_EI_RESERVED = 4,
	MXFS_EI_CHILD    = 8,
};

/*
 * 以下结构体表达逻辑布局与内存交换格式。
 * 磁盘读写必须按上面的固定字节偏移显式做小端编解码，禁止直接 memcpy 结构体。
 */
struct mxfs_timestamp {
	s64 sec;
	u32 nsec;
	u32 reserved;
};

struct mxfs_extent_header {
	u32 magic;
	u16 entries;
	u16 depth;
	u32 flags;
	u32 reserved;
};

/* 连续映射 [logical_start, logical_start + length) -> [physical_start, physical_start + length)。 */
struct mxfs_extent {
	u32 logical_start;
	u32 length;
	u64 physical_start;
};

/* 内部索引项，logical_start 等于 child_block 子节点的最小逻辑块号。 */
struct mxfs_extent_index {
	u32 logical_start;
	u32 reserved;
	u64 child_block;
};

/* 内嵌在 inode 末尾 128 B 的根节点：depth=0 存 Extent，depth=1 存 Index。 */
struct mxfs_extent_root {
	struct mxfs_extent_header header;
	union {
		struct mxfs_extent extents[MXFS_EXTENT_ROOT_MAX];
		struct mxfs_extent_index indexes[MXFS_EXTENT_ROOT_MAX];
	};
};

/* 独占一个 4096 B 数据块的外部节点；最大深度为 1 时仅作为 depth=0 的叶子节点。 */
struct mxfs_extent_node {
	struct mxfs_extent_header header;
	union {
		struct mxfs_extent extents[MXFS_EXTENT_NODE_MAX];
		struct mxfs_extent_index indexes[MXFS_EXTENT_NODE_MAX];
	};
};

struct mxfs_disk_inode {
	u32 mode;
	u32 nlink;
	u32 uid;
	u32 gid;
	u64 size;
	u64 blocks;

	struct mxfs_timestamp atime;
	struct mxfs_timestamp mtime;
	struct mxfs_timestamp ctime;
	struct mxfs_timestamp btime;

	u32 flags;
	u32 generation;
	u8 reserved[MXFS_INO_RESERVED_LEN];

	struct mxfs_extent_root extent_root;
};

_Static_assert(MXFS_INODES_PER_BLOCK == 16, "4 KiB block must hold 16 inodes");
_Static_assert(MXFS_EXTENT_ROOT_MAX == 7, "extent root capacity must be 7");
_Static_assert(MXFS_EXTENT_NODE_MAX == 255, "extent node capacity must be 255");
_Static_assert(sizeof(struct mxfs_timestamp) == MXFS_TS_SIZE, "timestamp must be 16 bytes");
_Static_assert(sizeof(struct mxfs_extent_header) == MXFS_EXTENT_HEADER_SIZE,
	       "extent header must be 16 bytes");
_Static_assert(sizeof(struct mxfs_extent) == MXFS_EXTENT_ENTRY_SIZE, "extent must be 16 bytes");
_Static_assert(sizeof(struct mxfs_extent_index) == MXFS_EXTENT_ENTRY_SIZE,
	       "extent index must be 16 bytes");
_Static_assert(sizeof(struct mxfs_extent_root) == MXFS_EXTENT_ROOT_BYTES,
	       "extent root must be 128 bytes");
_Static_assert(sizeof(struct mxfs_extent_node) == MXFS_BLOCK_SIZE,
	       "extent node must fill one 4 KiB block");
_Static_assert(sizeof(struct mxfs_disk_inode) == MXFS_INODE_SIZE, "inode must be 256 bytes");
_Static_assert(MXFS_INO_EXTENT_ROOT + MXFS_EXTENT_ROOT_BYTES == MXFS_INODE_SIZE,
	       "inode layout must end at 256 bytes");
_Static_assert(__builtin_offsetof(struct mxfs_disk_inode, mode) == MXFS_INO_MODE &&
	       __builtin_offsetof(struct mxfs_disk_inode, nlink) == MXFS_INO_NLINK &&
	       __builtin_offsetof(struct mxfs_disk_inode, uid) == MXFS_INO_UID &&
	       __builtin_offsetof(struct mxfs_disk_inode, gid) == MXFS_INO_GID &&
	       __builtin_offsetof(struct mxfs_disk_inode, size) == MXFS_INO_SIZE &&
	       __builtin_offsetof(struct mxfs_disk_inode, blocks) == MXFS_INO_BLOCKS &&
	       __builtin_offsetof(struct mxfs_disk_inode, atime) == MXFS_INO_ATIME &&
	       __builtin_offsetof(struct mxfs_disk_inode, mtime) == MXFS_INO_MTIME &&
	       __builtin_offsetof(struct mxfs_disk_inode, ctime) == MXFS_INO_CTIME &&
	       __builtin_offsetof(struct mxfs_disk_inode, btime) == MXFS_INO_BTIME &&
	       __builtin_offsetof(struct mxfs_disk_inode, flags) == MXFS_INO_FLAGS &&
	       __builtin_offsetof(struct mxfs_disk_inode, generation) == MXFS_INO_GENERATION &&
	       __builtin_offsetof(struct mxfs_disk_inode, reserved) == MXFS_INO_RESERVED &&
	       __builtin_offsetof(struct mxfs_disk_inode, extent_root) == MXFS_INO_EXTENT_ROOT,
	       "logical mxfs_disk_inode offsets must match on-disk byte offsets");

/* 仅供内存使用。所有起始位置都是从盘首算起的绝对块号。 */
struct mxfs_layout {
	u64 block_count;
	u64 inode_count;
	u64 block_bitmap_start;
	u64 inode_bitmap_start;
	u64 inode_table_start;
	u64 data_start;
};

static inline u64 mxfs_ceil_div(u64 n, unsigned int d)
{
	return n / d + (n % d != 0);
}

static inline bool mxfs_compute_layout(u64 blocks, u64 inodes, struct mxfs_layout *layout)
{
	/* 先除再加。即使两个计数均为 u64 最大值，三个区域各自也不超过 2^60 块。 */
	u64 block_bitmap = mxfs_ceil_div(blocks, MXFS_BITS_PER_BLOCK);
	u64 inode_bitmap = mxfs_ceil_div(inodes, MXFS_BITS_PER_BLOCK);
	u64 inode_table = mxfs_ceil_div(inodes, MXFS_INODES_PER_BLOCK);

	layout->block_count = blocks;
	layout->inode_count = inodes;
	layout->block_bitmap_start = 1;
	layout->inode_bitmap_start = layout->block_bitmap_start + block_bitmap;
	layout->inode_table_start = layout->inode_bitmap_start + inode_bitmap;
	layout->data_start = layout->inode_table_start + inode_table;
	return inodes >= MXFS_ROOT_INO && layout->data_start < blocks;
}

/* 将 1-based 的 inode 编号换算为绝对块号与块内字节偏移，先检查边界避免溢出。 */
static inline bool mxfs_inode_loc(const struct mxfs_layout *layout, u64 ino,
				  u64 *block_no, unsigned int *offset)
{
	u64 index, rel_block;

	if (!layout || !block_no || !offset)
		return false;
	if (ino < MXFS_ROOT_INO || ino > layout->inode_count)
		return false;
	if (layout->inode_table_start >= layout->data_start ||
	    layout->data_start > layout->block_count)
		return false;
	index = ino - 1;
	rel_block = index / MXFS_INODES_PER_BLOCK;
	if (rel_block >= layout->data_start - layout->inode_table_start)
		return false;
	*block_no = layout->inode_table_start + rel_block;
	*offset = (unsigned int)(index % MXFS_INODES_PER_BLOCK) * MXFS_INODE_SIZE;
	return true;
}

#endif
