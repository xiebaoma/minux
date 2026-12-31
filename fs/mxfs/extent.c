#include <minux/errno.h>
#include <minux/limits.h>
#include "internal.h"

static void encode_header(u8 *dst, const struct mxfs_extent_header *hdr)
{
	mxfs_put_le32(dst + MXFS_EH_MAGIC, hdr->magic);
	mxfs_put_le16(dst + MXFS_EH_ENTRIES, hdr->entries);
	mxfs_put_le16(dst + MXFS_EH_DEPTH, hdr->depth);
	mxfs_put_le32(dst + MXFS_EH_FLAGS, hdr->flags);
	mxfs_put_le32(dst + MXFS_EH_RESERVED, hdr->reserved);
}

static void decode_header(const u8 *src, struct mxfs_extent_header *hdr)
{
	hdr->magic = mxfs_get_le32(src + MXFS_EH_MAGIC);
	hdr->entries = mxfs_get_le16(src + MXFS_EH_ENTRIES);
	hdr->depth = mxfs_get_le16(src + MXFS_EH_DEPTH);
	hdr->flags = mxfs_get_le32(src + MXFS_EH_FLAGS);
	hdr->reserved = mxfs_get_le32(src + MXFS_EH_RESERVED);
}

static void encode_extent(u8 *dst, const struct mxfs_extent *ext)
{
	mxfs_put_le32(dst + MXFS_EX_LOGICAL, ext->logical_start);
	mxfs_put_le32(dst + MXFS_EX_LENGTH, ext->length);
	mxfs_put_le64(dst + MXFS_EX_PHYSICAL, ext->physical_start);
}

static void decode_extent(const u8 *src, struct mxfs_extent *ext)
{
	ext->logical_start = mxfs_get_le32(src + MXFS_EX_LOGICAL);
	ext->length = mxfs_get_le32(src + MXFS_EX_LENGTH);
	ext->physical_start = mxfs_get_le64(src + MXFS_EX_PHYSICAL);
}

static void encode_index(u8 *dst, const struct mxfs_extent_index *idx)
{
	mxfs_put_le32(dst + MXFS_EI_LOGICAL, idx->logical_start);
	mxfs_put_le32(dst + MXFS_EI_RESERVED, idx->reserved);
	mxfs_put_le64(dst + MXFS_EI_CHILD, idx->child_block);
}

static void decode_index(const u8 *src, struct mxfs_extent_index *idx)
{
	idx->logical_start = mxfs_get_le32(src + MXFS_EI_LOGICAL);
	idx->reserved = mxfs_get_le32(src + MXFS_EI_RESERVED);
	idx->child_block = mxfs_get_le64(src + MXFS_EI_CHILD);
}

static void encode_entries(u8 *dst, size_t total_bytes, const struct mxfs_extent_header *hdr,
			   const struct mxfs_extent *extents,
			   const struct mxfs_extent_index *indexes, u16 max_entries)
{
	u16 limit = hdr->entries < max_entries ? hdr->entries : max_entries;
	u8 *entry = dst + MXFS_EXTENT_HEADER_SIZE;

	memset(dst, 0, total_bytes);
	encode_header(dst, hdr);
	for (u16 i = 0; i < limit; i++, entry += MXFS_EXTENT_ENTRY_SIZE) {
		if (hdr->depth == 0)
			encode_extent(entry, &extents[i]);
		else
			encode_index(entry, &indexes[i]);
	}
}

static void decode_entries(const u8 *src, struct mxfs_extent_header *hdr,
			   struct mxfs_extent *extents,
			   struct mxfs_extent_index *indexes, u16 max_entries)
{
	const u8 *entry = src + MXFS_EXTENT_HEADER_SIZE;
	u16 limit;

	decode_header(src, hdr);
	limit = hdr->entries < max_entries ? hdr->entries : max_entries;
	for (u16 i = 0; i < limit; i++, entry += MXFS_EXTENT_ENTRY_SIZE) {
		if (hdr->depth == 0)
			decode_extent(entry, &extents[i]);
		else
			decode_index(entry, &indexes[i]);
	}
}

static int validate_header(const struct mxfs_extent_header *hdr, u16 max_entries, u16 max_depth)
{
	if (hdr->magic != MXFS_EXTENT_MAGIC)
		return -EINVAL;
	if (hdr->depth > max_depth || hdr->entries > max_entries)
		return -EINVAL;
	if (hdr->flags || hdr->reserved)
		return -EINVAL;
	if (hdr->depth > 0 && !hdr->entries)
		return -EINVAL;
	return 0;
}

static int validate_extents(const struct mxfs_extent *extents, u16 entries,
			    const struct mxfs_layout *layout)
{
	for (u16 i = 0; i < entries; i++) {
		const struct mxfs_extent *ext = &extents[i];

		if (!ext->length || ext->length > UINT_MAX - ext->logical_start)
			return -EINVAL;
		if (ext->physical_start < layout->data_start ||
		    ext->physical_start >= layout->block_count ||
		    ext->length > layout->block_count - ext->physical_start)
			return -EINVAL;
		if (i > 0) {
			u64 prev_end = (u64)extents[i - 1].logical_start + extents[i - 1].length;

			if (prev_end > ext->logical_start)
				return -EINVAL;
		}
	}
	return 0;
}

static int validate_indexes(const struct mxfs_extent_index *indexes, u16 entries,
			    const struct mxfs_layout *layout)
{
	for (u16 i = 0; i < entries; i++) {
		const struct mxfs_extent_index *idx = &indexes[i];

		if (idx->reserved)
			return -EINVAL;
		if (idx->child_block < layout->data_start ||
		    idx->child_block >= layout->block_count)
			return -EINVAL;
		if (i > 0 && indexes[i - 1].logical_start >= idx->logical_start)
			return -EINVAL;
		for (u16 j = 0; j < i; j++)
			if (indexes[j].child_block == idx->child_block)
				return -EINVAL;
	}
	return 0;
}

void mxfs_extent_root_init(struct mxfs_extent_root *root)
{
	memset(root, 0, sizeof(*root));
	root->header.magic = MXFS_EXTENT_MAGIC;
}

void mxfs_extent_root_encode(u8 *dst, const struct mxfs_extent_root *root)
{
	encode_entries(dst, MXFS_EXTENT_ROOT_BYTES, &root->header,
		       root->extents, root->indexes, MXFS_EXTENT_ROOT_MAX);
}

void mxfs_extent_root_decode(const u8 *src, struct mxfs_extent_root *root)
{
	memset(root, 0, sizeof(*root));
	decode_entries(src, &root->header, root->extents, root->indexes, MXFS_EXTENT_ROOT_MAX);
}

int mxfs_extent_root_validate(const struct mxfs_extent_root *root,
			      const struct mxfs_layout *layout)
{
	int err;

	if (!root || !layout || layout->data_start >= layout->block_count)
		return -EINVAL;
	err = validate_header(&root->header, MXFS_EXTENT_ROOT_MAX, MXFS_EXTENT_MAX_DEPTH);
	if (err)
		return err;
	if (root->header.depth == 0)
		return validate_extents(root->extents, root->header.entries, layout);
	return validate_indexes(root->indexes, root->header.entries, layout);
}

void mxfs_extent_node_init(struct mxfs_extent_node *node)
{
	memset(node, 0, sizeof(*node));
	node->header.magic = MXFS_EXTENT_MAGIC;
}

void mxfs_extent_node_encode(u8 *dst, const struct mxfs_extent_node *node)
{
	encode_entries(dst, MXFS_BLOCK_SIZE, &node->header,
		       node->extents, node->indexes, MXFS_EXTENT_NODE_MAX);
}

void mxfs_extent_node_decode(const u8 *src, struct mxfs_extent_node *node)
{
	memset(node, 0, sizeof(*node));
	decode_entries(src, &node->header, node->extents, node->indexes, MXFS_EXTENT_NODE_MAX);
}

int mxfs_extent_node_validate(const struct mxfs_extent_node *node,
			      const struct mxfs_layout *layout)
{
	int err;

	if (!node || !layout || layout->data_start >= layout->block_count)
		return -EINVAL;
	/* 最大树深度为 1，外部节点只能是 depth = 0 的叶子节点。 */
	err = validate_header(&node->header, MXFS_EXTENT_NODE_MAX, 0);
	if (err)
		return err;
	return validate_extents(node->extents, node->header.entries, layout);
}
