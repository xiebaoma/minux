#include <minux/errno.h>
#include <minux/fs.h>
#include <minux/limits.h>
#include <minux/slab.h>
#include "internal.h"

/* 调用者持实例锁，目录扫描期间只加载一次树。 */
struct dir_slot {
	u64 block;	/* 物理块号，0 表示需要扩容 */
	unsigned int offset;
	u16 space;
};

static size_t record_size(size_t len)
{
	return (MXFS_DE_NAME + len + MXFS_DIR_ALIGN - 1) & ~(MXFS_DIR_ALIGN - 1);
}

static bool valid_name(const char *name, size_t len)
{
	if (!len || len > MXFS_NAME_MAX || (len == 1 && name[0] == '.') ||
	    (len == 2 && name[0] == '.' && name[1] == '.'))
		return false;
	for (size_t i = 0; i < len; i++)
		if (!name[i] || name[i] == '/')
			return false;
	return true;
}

/* 只有完整扫描后才能判定名字不存在，悬空的 inode 引用属于磁盘错误。 */
static int metadata_error(int err)
{
	return err == -EINVAL || err == -ENOENT ? -EIO : err;
}

static int mxfs_dir_load_locked(struct mxfs_request *req, u64 ino)
{
	struct mxfs_disk_inode *dir = &req->tree.inode;
	struct mxfs_extent_header *hdr = &dir->extent_root.header;
	int err = mxfs_load_inode_locked(req->fs, ino, &req->slot, dir);

	if (err)
		return metadata_error(err);
	if ((dir->mode & MXFS_MODE_TYPE) != MXFS_MODE_DIR ||
	    dir->size > MXFS_MAX_FILE_SIZE || dir->size % MXFS_BLOCK_SIZE)
		return -EIO;
	err = mxfs_tree_load_locked(req->fs, &req->tree);
	if (err)
		return metadata_error(err);
	/* 树已保证逻辑区间互不重叠且不超过 EOF，扣除索引块后须恰好覆盖目录。 */
	if (dir->blocks != dir->size / MXFS_BLOCK_SIZE + (hdr->depth ? hdr->entries : 0))
		return -EIO;
	return 0;
}

static int check_record(struct mxfs *fs, const u8 *p, unsigned int left)
{
	if (left < MXFS_DIR_MIN)
		return -EIO;
	u16 rec = mxfs_get_le16(p + MXFS_DE_REC_LEN);
	u8 len = p[MXFS_DE_NAME_LEN], type = p[MXFS_DE_TYPE];
	u64 ino = mxfs_get_le64(p + MXFS_DE_INO);

	if (rec < MXFS_DIR_MIN || rec % MXFS_DIR_ALIGN || rec > left ||
	    len > rec - MXFS_DE_NAME)
		return -EIO;
	if (ino && (ino == MXFS_ROOT_INO || mxfs_inode_allocated_locked(fs, ino) ||
		    (type != DT_REG && type != DT_DIR) ||
		    !valid_name((const char *)p + MXFS_DE_NAME, len)))
		return -EIO;
	return rec;
}

static int read_dir_block(struct mxfs_request *req, u32 logical, u64 *block)
{
	*block = mxfs_tree_lookup(&req->tree, logical);
	if (!*block)
		return -EIO;
	return mxfs_read_block(req->fs->dev, *block, req->fs->scratch);
}

static int find_name(struct mxfs_request *req, const char *name, size_t len,
		     struct dir_slot *slot, struct mxfs_slot *child, struct mxfs_entry *out)
{
	struct mxfs *fs = req->fs;
	u8 type = 0;

	for (u64 base = 0; base < req->tree.inode.size; base += MXFS_BLOCK_SIZE) {
		u64 block;
		int err = read_dir_block(req, base / MXFS_BLOCK_SIZE, &block);

		if (err)
			return err;
		for (unsigned int off = 0; off < MXFS_BLOCK_SIZE;) {
			const u8 *p = fs->scratch + off;
			int rec = check_record(fs, p, MXFS_BLOCK_SIZE - off);

			if (rec < 0)
				return rec;
			u64 ino = mxfs_get_le64(p + MXFS_DE_INO);

			if (!ino) {
				/* 后续读块、分配 inode 都会覆盖 scratch，仅记录位置。 */
				if (!slot->block && (size_t)rec >= record_size(len))
					*slot = (struct dir_slot){ block, off, rec };
			} else if (p[MXFS_DE_NAME_LEN] == len && !memcmp(p + MXFS_DE_NAME, name, len)) {
				if (out->ino)
					return -EIO;
				*slot = (struct dir_slot){ block, off, rec };
				out->ino = ino;
				type = p[MXFS_DE_TYPE];
			}
			off += rec;
		}
	}
	if (!out->ino)
		return 0;
	int err = mxfs_load_inode_locked(fs, out->ino, child, &out->inode);

	if (err)
		return metadata_error(err);
	if ((type == DT_DIR ? out->inode.nlink < 2 : out->inode.nlink != 1) ||
	    out->inode.size > MXFS_MAX_FILE_SIZE ||
	    ((out->inode.mode & MXFS_MODE_TYPE) == MXFS_MODE_DIR) != (type == DT_DIR))
		return -EIO;
	return 0;
}

static void insert_record(u8 *p, unsigned int space, u64 ino, u8 type,
			  const char *name, size_t len)
{
	unsigned int rec = record_size(len);

	memset(p, 0, space);
	if (space - rec < MXFS_DIR_MIN)
		rec = space;
	else
		mxfs_put_le16(p + rec + MXFS_DE_REC_LEN, space - rec);
	mxfs_put_le64(p + MXFS_DE_INO, ino);
	mxfs_put_le16(p + MXFS_DE_REC_LEN, rec);
	p[MXFS_DE_NAME_LEN] = len;
	p[MXFS_DE_TYPE] = type;
	memcpy(p + MXFS_DE_NAME, name, len);
}

static int add_entry(struct mxfs_request *req, const char *name, size_t len, u32 mode,
		     const struct dir_slot *slot, struct mxfs_entry *out)
{
	struct mxfs *fs = req->fs;
	struct mxfs_slot child = { .buf = fs->scratch };
	bool is_dir = (mode & MXFS_MODE_TYPE) == MXFS_MODE_DIR;
	u8 *data;
	int err;

	if (is_dir && req->tree.inode.nlink == UINT_MAX)
		return -EMLINK;
	if (!slot->block && out->dir_size == MXFS_MAX_FILE_SIZE)
		return -EFBIG;
	data = kmalloc(MXFS_BLOCK_SIZE);
	if (!data)
		return -ENOMEM;
	if (slot->block) {
		err = mxfs_read_block(fs->dev, slot->block, data);
		if (err)
			goto done;
	} else {
		/* 扩容可能耗尽块或叶子。保留子表块，让回滚无需再次读取设备。 */
		child.buf = kmalloc(MXFS_BLOCK_SIZE);
		if (!child.buf) {
			err = -ENOMEM;
			goto done;
		}
	}
	/* 新文件先落盘，目录项最后建立引用。扩容使用独立的目录块缓冲区。 */
	err = mxfs_inode_create_locked(fs, mode, &out->ino, &out->inode, &child);
	if (err)
		goto done;
	/* 复用空槽时 mkdir 也要更新父 inode，不能覆盖同一表块里的新槽。 */
	if (child.block == req->slot.block)
		memcpy(req->slot.buf, child.buf, MXFS_BLOCK_SIZE);
	if (is_dir)
		req->tree.inode.nlink++;
	insert_record(data + slot->offset, slot->space, out->ino, is_dir ? DT_DIR : DT_REG,
		      name, len);
	if (slot->block) {
		err = mxfs_write_locked(fs, slot->block, data, true);
		if (!err && is_dir)
			err = mxfs_store_inode_locked(fs, &req->slot, &req->tree.inode);
	} else {
		err = mxfs_write_chunk_locked(req, 0, out->dir_size, data,
					      MXFS_BLOCK_SIZE, true);
	}
	if (!err) {
		out->created = true;
		out->dir_size = req->tree.inode.size;
	} else if (!fs->failed) {
		/* 映射准备失败已退回未引用的数据块。写入或刷新失败则冻结，不回滚。 */
		int rollback = mxfs_clear_inode_locked(fs, out->ino, &child);

		if (rollback)
			err = rollback;
	}
done:
	if (!slot->block)
		kfree(child.buf);
	kfree(data);
	return err;
}

int mxfs_dir_open_locked(struct mxfs *fs, u64 dir, const char *name, size_t len,
			 u32 mode, struct mxfs_entry *out)
{
	struct mxfs_request req = { .fs = fs };
	struct mxfs_slot child = { .buf = fs->scratch };
	struct dir_slot slot = { .space = MXFS_BLOCK_SIZE };
	int err;

	if (!valid_name(name, len))
		return -EINVAL;
	*out = (struct mxfs_entry){ 0 };
	req.slot.buf = mode ? kmalloc(MXFS_BLOCK_SIZE) : fs->scratch;
	if (!req.slot.buf)
		return -ENOMEM;
	err = mxfs_dir_load_locked(&req, dir);
	if (!err && !req.tree.inode.nlink)
		err = -ENOENT;
	if (!err) {
		out->dir_size = req.tree.inode.size;
		err = find_name(&req, name, len, &slot, &child, out);
		if (!err && out->ino && (mode & MXFS_MODE_TYPE) == MXFS_MODE_DIR)
			err = -EEXIST;
		if (!err && !out->ino && !mode)
			err = -ENOENT;
		if (!err && !out->ino)
			err = add_entry(&req, name, len, mode, &slot, out);
	}
	mxfs_tree_release(&req.tree);
	if (mode)
		kfree(req.slot.buf);
	return err;
}

static int emit_entries(struct mxfs_request *req, struct dir_context *ctx)
{
	struct mxfs *fs = req->fs;
	/* rmdir 传 NULL，仍校验所有记录，包括后续块。 */
	u64 offset = ctx ? ctx->pos - 2 : 0;
	bool nonempty = false;

	if (offset > req->tree.inode.size)
		return -EINVAL;
	for (u64 base = offset - offset % MXFS_BLOCK_SIZE;
	     base < req->tree.inode.size; base += MXFS_BLOCK_SIZE) {
		u64 block;
		int err = read_dir_block(req, base / MXFS_BLOCK_SIZE, &block);

		if (err)
			return err;
		/* lseek 可以给出任意位置，先从块首验证是否为真实记录边界。 */
		for (unsigned int off = 0; off < MXFS_BLOCK_SIZE;) {
			const u8 *p = fs->scratch + off;
			int rec = check_record(fs, p, MXFS_BLOCK_SIZE - off);

			if (rec < 0)
				return rec;
			u64 ino = mxfs_get_le64(p + MXFS_DE_INO);
			size_t next = base + off + rec + 2;

			if (!ctx) {
				nonempty |= ino != 0;
			} else if (base + off < offset) {
				if (next > ctx->pos)
					return -EINVAL;
			} else {
				if (ino && ctx->actor && !ctx->actor(ctx, (const char *)p + MXFS_DE_NAME,
						       p[MXFS_DE_NAME_LEN], next, ino, p[MXFS_DE_TYPE]))
					return 0;
				ctx->pos = next;
			}
			off += rec;
		}
	}
	return nonempty ? -ENOTEMPTY : 0;
}

int mxfs_dir_iterate_locked(struct mxfs *fs, u64 dir, u64 parent, struct dir_context *ctx)
{
	struct mxfs_request req = { .fs = fs, .slot.buf = fs->scratch };
	int err = mxfs_dir_load_locked(&req, dir);

	if (err)
		goto out;
	if (!ctx->pos) {
		if (!ctx->actor(ctx, ".", 1, 1, dir, DT_DIR))
			goto out;
		ctx->pos = 1;
	}
	if (ctx->pos == 1) {
		if (!ctx->actor(ctx, "..", 2, 2, parent, DT_DIR))
			goto out;
		ctx->pos = 2;
	}
	err = emit_entries(&req, ctx);
out:
	mxfs_tree_release(&req.tree);
	return err;
}

/* 尚未发布的实例由挂载者独占。检查根目录的所有记录，不逐个读取子 inode。 */
int mxfs_dir_root(struct mxfs *fs, struct mxfs_disk_inode *root)
{
	struct mxfs_request req = { .fs = fs, .slot.buf = fs->scratch };
	struct dir_context ctx = { .pos = 2 };
	int err = mxfs_dir_load_locked(&req, MXFS_ROOT_INO);

	if (!err)
		err = emit_entries(&req, &ctx);
	if (!err)
		*root = req.tree.inode;
	mxfs_tree_release(&req.tree);
	return err;
}

static int check_empty(struct mxfs *fs, u64 ino)
{
	struct mxfs_request req = { .fs = fs, .slot.buf = fs->scratch };
	int err = mxfs_dir_load_locked(&req, ino);

	if (!err)
		err = emit_entries(&req, NULL);
	mxfs_tree_release(&req.tree);
	return err;
}

int mxfs_dir_remove_locked(struct mxfs *fs, u64 dir, const char *name, size_t len,
			   u64 ino, bool is_dir)
{
	struct mxfs_request req = { .fs = fs };
	struct mxfs_disk_inode *parent = &req.tree.inode;
	struct mxfs_entry target = { 0 };
	struct dir_slot slot = { 0 };
	struct mxfs_slot child;
	int err = -ENOMEM;

	if (ino <= MXFS_ROOT_INO || ino == dir || !valid_name(name, len))
		return -EINVAL;
	req.slot.buf = kmalloc(MXFS_BLOCK_SIZE);
	child.buf = kmalloc(MXFS_BLOCK_SIZE);
	if (!req.slot.buf || !child.buf)
		goto out;
	err = mxfs_dir_load_locked(&req, dir);
	if (err)
		goto out;
	err = find_name(&req, name, len, &slot, &child, &target);
	if (err)
		goto out;
	if (!parent->nlink || target.ino != ino) {
		err = -ENOENT;
		goto out;
	}
	if (((target.inode.mode & MXFS_MODE_TYPE) == MXFS_MODE_DIR) != is_dir) {
		err = -EIO;
		goto out;
	}
	if (is_dir) {
		err = check_empty(fs, ino);
		if (err)
			goto out;
		if (target.inode.nlink != 2 || parent->nlink <= 2) {
			err = -EIO;
			goto out;
		}
		parent->nlink--;
	}
	/* 父子表块已保留。重新读回名字所在块，原地留下等长空槽。 */
	err = mxfs_read_block(fs->dev, slot.block, fs->scratch);
	if (err)
		goto out;
	u8 *p = fs->scratch + slot.offset;

	if (p[MXFS_DE_TYPE] != (is_dir ? DT_DIR : DT_REG) ||
	    mxfs_get_le64(p + MXFS_DE_INO) != ino ||
	    mxfs_get_le16(p + MXFS_DE_REC_LEN) != slot.space ||
	    p[MXFS_DE_NAME_LEN] != len || memcmp(p + MXFS_DE_NAME, name, len)) {
		err = -EIO;
		goto out;
	}
	memset(p, 0, slot.space);
	mxfs_put_le16(p + MXFS_DE_REC_LEN, slot.space);
	err = mxfs_write_locked(fs, slot.block, fs->scratch, true);
	if (err)
		goto out;
	target.inode.nlink -= is_dir ? 2 : 1;
	err = mxfs_store_inode_locked(fs, &child, &target.inode);
	if (!err && is_dir) {
		if (child.block == req.slot.block)
			memcpy(req.slot.buf, child.buf, MXFS_BLOCK_SIZE);
		err = mxfs_store_inode_locked(fs, &req.slot, parent);
	}
out:
	mxfs_tree_release(&req.tree);
	kfree(child.buf);
	kfree(req.slot.buf);
	return err;
}
