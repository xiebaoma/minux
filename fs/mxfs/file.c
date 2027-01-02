#include <minux/errno.h>
#include <minux/limits.h>
#include <minux/slab.h>
#include "internal.h"

static size_t chunk_size(u64 offset, size_t remaining)
{
	size_t room = MXFS_BLOCK_SIZE - offset % MXFS_BLOCK_SIZE;

	return remaining < room ? remaining : room;
}

static ssize_t read_bytes(struct mxfs_request *req, u64 offset, u8 *dst, size_t count)
{
	struct mxfs *fs = req->fs;
	const struct mxfs_tree *tree = &req->tree;
	size_t done = 0;

	if (count > tree->inode.size - offset)
		count = tree->inode.size - offset;
	while (done < count) {
		size_t n = chunk_size(offset, count - done);
		u64 block = mxfs_tree_lookup(tree, offset / MXFS_BLOCK_SIZE);

		if (!block) {
			memset(dst + done, 0, n);
		} else {
			/* 整块读成功后才复制，扇区中途失败不会污染短读之后的缓冲区。 */
			int err = mxfs_read_block(fs->dev, block, fs->scratch);

			if (err)
				return done ? (ssize_t)done : err;
			memcpy(dst + done, fs->scratch + offset % MXFS_BLOCK_SIZE, n);
		}
		offset += n;
		done += n;
	}
	return done;
}

/* 跨块跳写时，旧 EOF 所在块可能留有未公开的尾部数据。中间的整块空洞无需处理。 */
static int clear_old_tail(struct mxfs *fs, const struct mxfs_tree *tree, u64 offset)
{
	u64 size = tree->inode.size;
	unsigned int tail = size % MXFS_BLOCK_SIZE;
	u64 block;
	int err;

	if (!tail || offset / MXFS_BLOCK_SIZE <= size / MXFS_BLOCK_SIZE)
		return 0;
	block = mxfs_tree_lookup(tree, size / MXFS_BLOCK_SIZE);
	if (!block)
		return 0;
	err = mxfs_read_block(fs->dev, block, fs->scratch);
	if (err || mxfs_zero_bytes(fs->scratch + tail, MXFS_BLOCK_SIZE - tail))
		return err;
	memset(fs->scratch + tail, 0, MXFS_BLOCK_SIZE - tail);
	return mxfs_write_locked(fs, block, fs->scratch, true);
}

/* 插入只修改本次请求的树副本。若准备失败，新数据块尚无盘上引用，可以安全退回。 */
static int map_new_block(struct mxfs *fs, struct mxfs_tree *tree, u32 logical,
			 u64 *block, unsigned int *dirty)
{
	int err = mxfs_alloc_block_locked(fs, block);

	if (err)
		return err;
	err = mxfs_tree_insert_locked(fs, tree, logical, *block, dirty);
	if (err && !fs->failed) {
		int rollback = mxfs_free_block_locked(fs, *block);

		if (rollback)
			return rollback;
	}
	return err;
}

/* 新映射或扩展必须按数据、外部叶子、inode 的顺序提交。普通覆盖留给调用者合并刷新。 */
int mxfs_write_chunk_locked(struct mxfs_request *req, u64 block, u64 offset,
			    const u8 *src, size_t n, bool commit)
{
	struct mxfs *fs = req->fs;
	struct mxfs_tree *tree = &req->tree;
	unsigned int pos = offset % MXFS_BLOCK_SIZE, dirty = 0;
	int err;

	if (!block) {
		err = map_new_block(fs, tree, offset / MXFS_BLOCK_SIZE, &block, &dirty);
		if (err)
			return err;
		if (n != MXFS_BLOCK_SIZE)
			memset(fs->scratch, 0, MXFS_BLOCK_SIZE);
	} else if (n != MXFS_BLOCK_SIZE) {
		err = mxfs_read_block(fs->dev, block, fs->scratch);
		if (err)
			return err;
		if (offset > tree->inode.size) {
			unsigned int tail = tree->inode.size % MXFS_BLOCK_SIZE;

			memset(fs->scratch + tail, 0, pos - tail);
		}
	}
	if (n != MXFS_BLOCK_SIZE) {
		memcpy(fs->scratch + pos, src, n);
		src = fs->scratch;
	}
	err = mxfs_write_locked(fs, block, src, commit);
	if (err || !commit)
		return err;
	err = mxfs_tree_sync_locked(fs, tree, dirty);
	if (err)
		return err;
	if (offset + n > tree->inode.size)
		tree->inode.size = offset + n;
	return mxfs_store_inode_locked(fs, &req->slot, &tree->inode);
}

static ssize_t write_bytes(struct mxfs_request *req, u64 offset, const u8 *src, size_t count)
{
	struct mxfs *fs = req->fs;
	struct mxfs_tree *tree = &req->tree;
	size_t done = 0, durable = 0;
	int err = clear_old_tail(fs, tree, offset);

	if (err)
		return err;
	while (done < count) {
		size_t n = chunk_size(offset, count - done);
		u64 block = mxfs_tree_lookup(tree, offset / MXFS_BLOCK_SIZE);
		bool commit = !block || offset + n > tree->inode.size;

		/* 在可能分配失败或更改映射之前，先确认前一段连续覆盖已持久化。 */
		if (commit && done != durable) {
			err = mxfs_flush_locked(fs);
			if (err)
				break;
			durable = done;
		}
		err = mxfs_write_chunk_locked(req, block, offset, src + done, n, commit);
		if (err)
			break;
		done += n;
		offset += n;
		if (commit)
			durable = done;
	}
	/* 后续 RMW 的读失败仍允许刷新前缀；写失败已冻结，不能再发 I/O。 */
	if (done != durable && !fs->failed) {
		int flush = mxfs_flush_locked(fs);

		if (flush)
			err = flush;
		else
			durable = done;
	}
	return durable ? (ssize_t)durable : err;
}

static ssize_t file_io_locked(struct mxfs_request *req, u64 ino, u64 offset,
			      void *dst, const void *src, size_t count)
{
	struct mxfs *fs = req->fs;
	struct mxfs_disk_inode *inode = &req->tree.inode;
	int err;

	if (fs->failed)
		return -EIO;
	if (!count)
		return 0;
	if (count > LONG_MAX)
		return -EOVERFLOW;
	if (src && (offset >= MXFS_MAX_FILE_SIZE || count > MXFS_MAX_FILE_SIZE - offset))
		return -EFBIG;

	/* 写请求保留表块直到最后一次提交。读请求解码完即可复用 scratch。 */
	req->slot.buf = src ? kmalloc(MXFS_BLOCK_SIZE) : fs->scratch;
	if (!req->slot.buf)
		return -ENOMEM;
	err = mxfs_load_inode_locked(fs, ino, &req->slot, inode);
	if (err)
		return err;
	if ((inode->mode & MXFS_MODE_TYPE) != MXFS_MODE_REG)
		return -EISDIR;
	if (inode->size > MXFS_MAX_FILE_SIZE)
		return -EFBIG;
	if (dst && offset >= inode->size)
		return 0;
	err = mxfs_tree_load_locked(fs, &req->tree);
	if (err)
		return err;
	return src ? write_bytes(req, offset, src, count) : read_bytes(req, offset, dst, count);
}

ssize_t mxfs_file_io_locked(struct mxfs *fs, u64 ino, u64 offset, void *dst, const void *src,
			    size_t count)
{
	struct mxfs_request req = { .fs = fs };
	ssize_t ret;

	if (!fs || !ino || ino > fs->layout.inode_count || (count && !dst && !src))
		return -EINVAL;
	ret = file_io_locked(&req, ino, offset, dst, src, count);
	mxfs_tree_release(&req.tree);
	if (src)
		kfree(req.slot.buf);
	return ret;
}

static ssize_t file_io(struct mxfs *fs, u64 ino, u64 offset, void *dst, const void *src,
		       size_t count)
{
	ssize_t ret;

	if (!fs)
		return -EINVAL;
	mutex_lock(&fs->lock);
	ret = mxfs_file_io_locked(fs, ino, offset, dst, src, count);
	mutex_unlock(&fs->lock);
	return ret;
}

ssize_t mxfs_file_read(struct mxfs *fs, u64 ino, u64 offset, void *buf, size_t count)
{
	return file_io(fs, ino, offset, buf, NULL, count);
}

ssize_t mxfs_file_write(struct mxfs *fs, u64 ino, u64 offset, const void *buf, size_t count)
{
	return file_io(fs, ino, offset, NULL, buf, count);
}
