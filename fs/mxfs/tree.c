#include <minux/errno.h>
#include <minux/limits.h>
#include <minux/slab.h>
#include "internal.h"

/* 一次请求最多解码 7 个叶子。先校验整棵树，后续二分查找不再有 I/O 失败路径。 */
static int load_leaf(struct mxfs *fs, struct mxfs_tree *tree, u16 i)
{
	const struct mxfs_extent_root *root = &tree->inode.extent_root;
	const struct mxfs_extent_index *idx = &root->indexes[i];
	struct mxfs_extent_node *leaf;
	const struct mxfs_extent *last;
	int err;

	if (!mxfs_blocks_allocated_locked(fs, idx->child_block, 1))
		return -EINVAL;
	err = mxfs_read_block(fs->dev, idx->child_block, fs->scratch);
	if (err)
		return err;
	leaf = kmalloc(sizeof(*leaf));
	if (!leaf)
		return -ENOMEM;
	tree->leaves[i] = leaf;
	mxfs_extent_node_decode(fs->scratch, leaf);
	if (mxfs_extent_node_validate(leaf, &fs->layout) || !leaf->header.entries ||
	    leaf->extents[0].logical_start != idx->logical_start)
		return -EINVAL;
	last = &leaf->extents[leaf->header.entries - 1];
	if (i + 1 < root->header.entries && last->logical_start + last->length > idx[1].logical_start)
		return -EINVAL;
	return 0;
}

/* 检查当前区间与之前所有叶子及本叶前 pos 项的物理重叠。 */
static bool overlaps_data(const struct mxfs_tree *tree, u16 leaf, u16 pos, u64 start, u64 end)
{
	const struct mxfs_extent_root *root = &tree->inode.extent_root;

	for (u16 i = 0; i <= leaf; i++) {
		const struct mxfs_extent_node *node = tree->leaves[i];
		const struct mxfs_extent *ex = node ? node->extents : root->extents;
		u16 count = i == leaf ? pos : node->header.entries;

		for (u16 j = 0; j < count; j++)
			if (ex[j].physical_start < end && start < ex[j].physical_start + ex[j].length)
				return true;
	}
	return false;
}

int mxfs_tree_load_locked(struct mxfs *fs, struct mxfs_tree *tree)
{
	const struct mxfs_extent_root *root = &tree->inode.extent_root;
	u16 leaves = root->header.depth ? root->header.entries : 0;
	u64 blocks = leaves, high = 0;
	u64 limit = mxfs_ceil_div(tree->inode.size, MXFS_BLOCK_SIZE);

	for (u16 i = 0; i < leaves; i++) {
		int err = load_leaf(fs, tree, i);

		if (err)
			return err;
	}
	for (u16 i = 0; i < (leaves ? leaves : 1); i++) {
		const struct mxfs_extent_node *node = tree->leaves[i];
		const struct mxfs_extent *ex = node ? node->extents : root->extents;
		u16 count = node ? node->header.entries : root->header.entries;

		for (u16 j = 0; j < count; j++, ex++) {
			u64 start = ex->physical_start, end = start + ex->length;

			/* v1 暂无预分配：最后一个映射块必须至少有一个字节在 EOF 内。 */
			if (ex->logical_start + ex->length > limit ||
			    !mxfs_blocks_allocated_locked(fs, start, ex->length))
				return -EINVAL;
			for (u16 k = 0; k < leaves; k++) {
				u64 child = root->indexes[k].child_block;

				if (start <= child && child < end)
					return -EINVAL;
			}
			/* 顺序分配的常见路径只需比较迄今最大的物理右端点。 */
			if (start < high && overlaps_data(tree, i, j, start, end))
				return -EINVAL;
			if (end > high)
				high = end;
			blocks += ex->length;
		}
	}
	return blocks == tree->inode.blocks ? 0 : -EINVAL;
}

void mxfs_tree_release(struct mxfs_tree *tree)
{
	for (u16 i = 0; i < MXFS_EXTENT_ROOT_MAX; i++)
		kfree(tree->leaves[i]);
}

/* 首个索引之前的空洞也归第一个叶子处理，插入时需要下调其索引键。 */
static u16 leaf_index(const struct mxfs_extent_root *root, u32 logical)
{
	u16 lo = 0, hi = root->header.depth ? root->header.entries : 0;

	while (lo < hi) {
		u16 mid = (lo + hi) / 2;

		if (root->indexes[mid].logical_start <= logical)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo ? lo - 1 : 0;
}

/* 返回第一个起点大于 logical 的位置，前一项是唯一可能覆盖目标的区间。 */
static u16 upper_bound(const struct mxfs_extent *ex, u16 count, u32 logical)
{
	u16 lo = 0, hi = count;

	while (lo < hi) {
		u16 mid = (lo + hi) / 2;

		if (ex[mid].logical_start <= logical)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

/* 物理块 0 固定为超级块，故只在已校验的树上用 0 表示空洞。 */
u64 mxfs_tree_lookup(const struct mxfs_tree *tree, u32 logical)
{
	const struct mxfs_extent_root *root = &tree->inode.extent_root;
	const struct mxfs_extent_node *leaf = tree->leaves[leaf_index(root, logical)];
	const struct mxfs_extent *ex = leaf ? leaf->extents : root->extents;
	u16 count = leaf ? leaf->header.entries : root->header.entries;
	u16 pos = upper_bound(ex, count, logical);

	if (!pos)
		return 0;
	ex += pos - 1;
	u32 delta = logical - ex->logical_start;

	return delta < ex->length ? ex->physical_start + delta : 0;
}

static bool adjacent(const struct mxfs_extent *a, const struct mxfs_extent *b)
{
	return a->logical_start + a->length == b->logical_start &&
	       a->physical_start + a->length == b->physical_start;
}

/* 只插入单块。左右区间已校验，合并后的终点不超过最右区间的终点。 */
static int insert_extent(struct mxfs_extent *ex, u16 *count, u16 capacity, u16 pos,
			 const struct mxfs_extent *add)
{
	struct mxfs_extent *left = pos ? &ex[pos - 1] : NULL;
	struct mxfs_extent *right = pos < *count ? &ex[pos] : NULL;

	if (left && left->logical_start + left->length > add->logical_start)
		return -EEXIST;
	if (left && adjacent(left, add)) {
		left->length++;
		if (right && adjacent(left, right)) {
			left->length += right->length;
			memmove(right, right + 1, (*count - pos - 1) * sizeof(*ex));
			(*count)--;
		}
	} else if (right && adjacent(add, right)) {
		right->logical_start--;
		right->physical_start--;
		right->length++;
	} else {
		if (*count == capacity)
			return -EFBIG;
		memmove(ex + pos + 1, ex + pos, (*count - pos) * sizeof(*ex));
		ex[pos] = *add;
		(*count)++;
	}
	return 0;
}

/* 原节点已满且无法合并。先取得全部资源，此后直到内存中的树构造完毕不再做 I/O。 */
static int grow_tree(struct mxfs *fs, struct mxfs_tree *tree, u16 i, u16 pos,
		     const struct mxfs_extent *add, unsigned int *dirty)
{
	struct mxfs_extent_root *root = &tree->inode.extent_root;
	struct mxfs_extent_node *old = tree->leaves[i], *leaf;
	const struct mxfs_extent *src = old ? old->extents : root->extents;
	u16 count = old ? MXFS_EXTENT_NODE_MAX : MXFS_EXTENT_ROOT_MAX;
	u16 keep = old ? (count + 1) / 2 : 0;
	u64 block;
	int err;

	if (old && root->header.entries == MXFS_EXTENT_ROOT_MAX)
		return -EFBIG;
	leaf = kmalloc(sizeof(*leaf));
	if (!leaf)
		return -ENOMEM;
	err = mxfs_alloc_block_locked(fs, &block);
	if (err) {
		kfree(leaf);
		return err;
	}

	/* 分配器用完 scratch 后，借其容纳有序的 8 或 256 项，写盘前复制到独立叶子。 */
	_Static_assert((MXFS_EXTENT_NODE_MAX + 1) * sizeof(struct mxfs_extent) == MXFS_BLOCK_SIZE,
		       "split array must fit scratch");
	struct mxfs_extent *all = (struct mxfs_extent *)fs->scratch;

	memcpy(all, src, pos * sizeof(*all));
	all[pos] = *add;
	memcpy(all + pos + 1, src + pos, (count - pos) * sizeof(*all));
	mxfs_extent_node_init(leaf);
	leaf->header.entries = count + 1 - keep;
	memcpy(leaf->extents, all + keep, leaf->header.entries * sizeof(*all));

	if (old) {
		old->header.entries = keep;
		memcpy(old->extents, all, keep * sizeof(*all));
		root->indexes[i].logical_start = all[0].logical_start;
		*dirty |= 1U << i;
		i++;
		u16 tail = root->header.entries - i;

		memmove(&root->indexes[i + 1], &root->indexes[i], tail * sizeof(*root->indexes));
		memmove(&tree->leaves[i + 1], &tree->leaves[i], tail * sizeof(*tree->leaves));
	} else {
		mxfs_extent_root_init(root);
		root->header.depth = 1;
	}
	root->indexes[i] = (struct mxfs_extent_index){
		.logical_start = leaf->extents[0].logical_start, .child_block = block,
	};
	tree->leaves[i] = leaf;
	root->header.entries++;
	tree->inode.blocks++;
	*dirty |= 1U << i;
	return 0;
}

int mxfs_tree_insert_locked(struct mxfs *fs, struct mxfs_tree *tree, u32 logical,
			    u64 physical, unsigned int *dirty)
{
	struct mxfs_extent_root *root = &tree->inode.extent_root;
	u16 i = leaf_index(root, logical);
	struct mxfs_extent_node *leaf = tree->leaves[i];
	struct mxfs_extent *ex = leaf ? leaf->extents : root->extents;
	u16 *count = leaf ? &leaf->header.entries : &root->header.entries;
	u16 capacity = leaf ? MXFS_EXTENT_NODE_MAX : MXFS_EXTENT_ROOT_MAX;
	struct mxfs_extent add = { logical, 1, physical };
	u16 pos = upper_bound(ex, *count, logical);
	int err;

	/* 单块插入的右开终点也必须可表示，不能在合并时回绕。 */
	if (logical == UINT_MAX)
		return -EFBIG;
	*dirty = 0;
	err = insert_extent(ex, count, capacity, pos, &add);
	if (err == -EFBIG)
		err = grow_tree(fs, tree, i, pos, &add, dirty);
	else if (!err && leaf) {
		root->indexes[i].logical_start = ex[0].logical_start;
		*dirty = 1U << i;
	}
	if (!err)
		tree->inode.blocks++;
	return err;
}

int mxfs_tree_sync_locked(struct mxfs *fs, const struct mxfs_tree *tree, unsigned int dirty)
{
	const struct mxfs_extent_root *root = &tree->inode.extent_root;

	/* 分裂时新叶在右，先持久化它，再缩短原叶。根索引由文件层最后提交。 */
	for (int i = root->header.entries - 1; i >= 0; i--) {
		if (!(dirty & (1U << i)))
			continue;
		mxfs_extent_node_encode(fs->scratch, tree->leaves[i]);
		int err = mxfs_write_locked(fs, root->indexes[i].child_block, fs->scratch, true);

		if (err)
			return err;
	}
	return 0;
}

/* 旧根也含有映射，必须保留到最后一个叶子归还。只遍历实际分配的区间。 */
static int free_tree_blocks(struct mxfs *fs, const struct mxfs_tree *tree)
{
	const struct mxfs_extent_root *root = &tree->inode.extent_root;
	u16 leaves = root->header.depth ? root->header.entries : 0;

	for (u16 i = 0; i < (leaves ? leaves : 1); i++) {
		const struct mxfs_extent_node *leaf = tree->leaves[i];
		const struct mxfs_extent *ex = leaf ? leaf->extents : root->extents;
		u16 count = leaf ? leaf->header.entries : root->header.entries;

		for (u16 j = 0; j < count; j++, ex++) {
			for (u32 k = 0; k < ex->length; k++) {
				int err = mxfs_free_block_locked(fs, ex->physical_start + k);

				if (err)
					return err;
			}
		}
	}
	for (u16 i = 0; i < leaves; i++) {
		int err = mxfs_free_block_locked(fs, root->indexes[i].child_block);

		if (err)
			return err;
	}
	return 0;
}

/* 先持久化空树，再归还位图。删除时还要清除 inode 槽，最后归还编号。 */
int mxfs_truncate_locked(struct mxfs *fs, u64 ino, bool evict)
{
	struct mxfs_tree old = { 0 };
	struct mxfs_disk_inode empty;
	struct mxfs_slot slot;
	int err;

	if (ino <= MXFS_ROOT_INO)
		return -EINVAL;
	slot.buf = kmalloc(MXFS_BLOCK_SIZE);
	if (!slot.buf)
		return -ENOMEM;
	err = mxfs_load_inode_locked(fs, ino, &slot, &old.inode);
	if (err)
		goto out;
	if (evict && old.inode.nlink) {
		err = -EBUSY;
		goto out;
	}
	if (!evict && (old.inode.mode & MXFS_MODE_TYPE) != MXFS_MODE_REG) {
		err = -EISDIR;
		goto out;
	}
	err = mxfs_tree_load_locked(fs, &old);
	if (err)
		goto out;
	if (old.inode.size || old.inode.blocks) {
		empty = old.inode;
		empty.size = empty.blocks = 0;
		mxfs_extent_root_init(&empty.extent_root);
		err = mxfs_store_inode_locked(fs, &slot, &empty);
		if (err)
			goto out;
		err = free_tree_blocks(fs, &old);
		if (err) {
			fs->failed = true;
			goto out;
		}
	}
	if (evict)
		err = mxfs_clear_inode_locked(fs, ino, &slot);
out:
	mxfs_tree_release(&old);
	kfree(slot.buf);
	return err;
}
