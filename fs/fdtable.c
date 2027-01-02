#include <minux/container_of.h>
#include <minux/errno.h>
#include <minux/fcntl.h>
#include <minux/fs.h>
#include <minux/irq.h>
#include <minux/limits.h>
#include <minux/slab.h>
#include <minux/stddef.h>
#include <minux/string.h>
#include <minux/syscall.h>
#include <minux/task.h>
#include <minux/uaccess.h>
#include "file_io.h"

_Static_assert(offsetof(struct minux_dirent64, d_name) == 19, "minux_dirent64 ABI layout");
#ifdef __x86_64__
_Static_assert(sizeof(struct minux_stat) == 144, "x86-64 stat ABI size");
_Static_assert(offsetof(struct minux_stat, st_nlink) == 16 &&
	       offsetof(struct minux_stat, st_mode) == 24 &&
	       offsetof(struct minux_stat, st_rdev) == 40,
	       "x86-64 stat ABI layout");
#else
_Static_assert(sizeof(struct minux_stat) == 128, "minux_stat ABI size");
#endif
_Static_assert(offsetof(struct minux_stat, st_size) == 48, "minux_stat st_size offset");
_Static_assert(offsetof(struct minux_stat, st_blocks) == 64, "minux_stat st_blocks offset");
_Static_assert(offsetof(struct minux_stat, st_atime) == 72, "minux_stat st_atime offset");

/* 每张表只由所属任务修改。不同进程的槽位可引用同一个打开文件。 */
static void file_get(struct file *file)
{
	__atomic_add_fetch(&file->refs, 1, __ATOMIC_RELAXED);
}

void file_put(struct file *file)
{
	if (__atomic_sub_fetch(&file->refs, 1, __ATOMIC_ACQ_REL) == 0) {
		if (file->stream && file->stream->release)
			file->stream->release(file);
		vfs_close(file);
		kfree(file);
	}
}

void fdtable_inherit(struct fdtable *child, const struct fdtable *parent)
{
	for (int fd = 0; fd < FD_MAX; fd++) {
		struct file *file = parent->slots[fd];

		if (file)
			file_get(file);
		child->slots[fd] = file;
	}
}

void fdtable_release(struct fdtable *table)
{
	for (int fd = 0; fd < FD_MAX; fd++) {
		struct file *file = table->slots[fd];

		if (file) {
			table->slots[fd] = NULL;
			file_put(file);
		}
	}
}

struct file *fd_get_file(int fd)
{
	if (fd < 0 || fd >= FD_MAX)
		return NULL;
	return task_current()->files.slots[fd];
}

static int unused_fd(const struct fdtable *table)
{
	for (int fd = 0; fd < FD_MAX; fd++)
		if (!table->slots[fd])
			return fd;
	return -EMFILE;
}

int fd_install(struct file *file)
{
	struct fdtable *table = &task_current()->files;
	int fd = unused_fd(table);

	if (fd >= 0)
		table->slots[fd] = file;
	return fd;
}

static int resolve_task_base(int dirfd, const char *path, struct path *start, struct path *root)
{
	const struct fs_struct *fs = &task_current()->fs;

	*root = fs->root.mnt ? fs->root : vfs_root;
	if (!root->mnt)
		return -EINVAL;
	if (path[0] == '/') {
		*start = *root;
		return 0;
	}
	if (dirfd == AT_FDCWD) {
		*start = fs->pwd.mnt ? fs->pwd : *root;
		return 0;
	}
	struct file *dir = fd_get_file(dirfd);

	if (!dir)
		return -EBADF;
	if (!dir->inode || !dir->inode->lookup || !dir->path.mnt)
		return -ENOTDIR;
	*start = dir->path;
	return 0;
}

int vfs_path_at(int dirfd, const char *path, int flags, struct path *out)
{
	struct path start, root;
	int err;

	if (!path || !out)
		return -EINVAL;
	if (!path[0])
		return -ENOENT;
	err = resolve_task_base(dirfd, path, &start, &root);
	if (err)
		return err;
	return vfs_walk_get(&start, &root, path, flags, out);
}

int user_path_at(int dirfd, uintptr_t u_path, int flags, struct path *out)
{
	char path[VFS_PATH_MAX];
	long err = copy_string_from_user(path, u_path, sizeof(path));

	if (err < 0)
		return err == -E2BIG ? -ENAMETOOLONG : (int)err;
	return vfs_path_at(dirfd, path, flags, out);
}

long sys_dup3(int oldfd, int newfd, int flags)
{
	struct file *source = fd_get_file(oldfd);
	struct fdtable *table = &task_current()->files;

	if (flags || oldfd == newfd)
		return -EINVAL;
	if (!source || newfd < 0 || newfd >= FD_MAX)
		return -EBADF;

	struct file *previous = table->slots[newfd];
	file_get(source);
	table->slots[newfd] = source;
	if (previous)
		file_put(previous);
	return newfd;
}

long sys_fcntl(int fd, unsigned int cmd, unsigned int arg)
{
	struct file *file = fd_get_file(fd);
	unsigned long irq;

	if (!file)
		return -EBADF;
	switch (cmd) {
	case F_GETFL:
		return file->access | file->flags;
	case F_SETFL:
		if (!file->stream)
			mutex_lock(&file->pos_lock);
		irq = arch_local_irq_save();
		file->flags = (file->flags & ~FILE_STATUS_FLAGS) | (arg & FILE_STATUS_FLAGS);
		arch_local_irq_restore(irq);
		if (!file->stream)
			mutex_unlock(&file->pos_lock);
		return 0;
	default:
		return -EINVAL;
	}
}

long sys_ioctl(int fd, unsigned int cmd, uintptr_t arg)
{
	struct file *file = fd_get_file(fd);

	if (!file)
		return -EBADF;
	if (!file->stream || !file->stream->ioctl)
		return -ENOTTY;
	return file->stream->ioctl(file, cmd, arg);
}

long sys_close(int fd)
{
	struct file *file = fd_get_file(fd);

	if (!file)
		return -EBADF;
	task_current()->files.slots[fd] = NULL;
	file_put(file);
	return 0;
}

int file_open_at(int dirfd, const char *path, int flags, struct file **out)
{
	struct path start, root;
	struct file *file;
	int err;

	if (!path || !out)
		return -EINVAL;
	if (!path[0])
		return -ENOENT;
	err = resolve_task_base(dirfd, path, &start, &root);
	if (err)
		return err;
	file = kmalloc(sizeof(*file));
	if (!file)
		return -ENOMEM;
	err = vfs_open_path(&start, &root, path, flags, file);
	if (err)
		kfree(file);
	else
		*out = file;
	return err;
}

int file_open(const char *path, int flags, struct file **out)
{
	return file_open_at(AT_FDCWD, path, flags, out);
}

long sys_openat(int dirfd, uintptr_t pathname, int flags, unsigned int mode)
{
	struct fdtable *table = &task_current()->files;
	struct path start, root;
	char path[VFS_PATH_MAX];
	struct file *file;
	int fd;
	long err = copy_string_from_user(path, pathname, sizeof(path));

	(void)mode; /* 当前没有权限模型。 */
	if (err < 0)
		return err == -E2BIG ? -ENAMETOOLONG : err;
	if (!path[0])
		return -ENOENT;
	err = resolve_task_base(dirfd, path, &start, &root);
	if (err)
		return err;
	/* 把可能失败的 fd 分配放在创建或截断文件之前。 */
	fd = unused_fd(table);
	if (fd < 0)
		return fd;
	file = kmalloc(sizeof(*file));
	if (!file)
		return -ENOMEM;
	err = vfs_open_path(&start, &root, path, flags, file);
	if (err) {
		kfree(file);
		return err;
	}
	table->slots[fd] = file;
	return fd;
}

long sys_chdir(uintptr_t pathname)
{
	struct path path;
	int err = user_path_at(AT_FDCWD, pathname, 0, &path);

	if (err)
		return err;
	if (!path.dentry->inode->lookup)
		err = -ENOTDIR;
	else
		vfs_fs_set_pwd(&task_current()->fs, &path);
	vfs_path_put(&path);
	return err;
}

long sys_fchdir(int fd)
{
	struct file *file = fd_get_file(fd);

	if (!file)
		return -EBADF;
	if (!file->inode || !file->inode->lookup || !file->path.mnt)
		return -ENOTDIR;
	vfs_fs_set_pwd(&task_current()->fs, &file->path);
	return 0;
}

long sys_mkdirat(int dirfd, uintptr_t pathname, unsigned int mode)
{
	struct path start, root;
	char path[VFS_PATH_MAX];
	long err = copy_string_from_user(path, pathname, sizeof(path));

	if (err < 0)
		return err == -E2BIG ? -ENAMETOOLONG : err;
	if (!path[0])
		return -ENOENT;
	err = resolve_task_base(dirfd, path, &start, &root);
	if (err)
		return err;
	return vfs_mkdir_path(&start, &root, path, mode);
}

long sys_unlinkat(int dirfd, uintptr_t pathname, int flags)
{
	struct path start, root;
	char path[VFS_PATH_MAX];
	long err;

	if (flags & ~AT_REMOVEDIR)
		return -EINVAL;
	err = copy_string_from_user(path, pathname, sizeof(path));
	if (err < 0)
		return err == -E2BIG ? -ENAMETOOLONG : err;
	if (!path[0])
		return -ENOENT;
	err = resolve_task_base(dirfd, path, &start, &root);
	if (err)
		return err;
	return vfs_unlink_path(&start, &root, path, flags);
}

long sys_renameat2(int olddirfd, uintptr_t oldpath, int newdirfd, uintptr_t newpath,
		   unsigned int flags)
{
	struct path old_start, new_start, root;
	char old_name[VFS_PATH_MAX], new_name[VFS_PATH_MAX];
	long err;

	if (flags & ~RENAME_NOREPLACE)
		return -EINVAL;
	err = copy_string_from_user(old_name, oldpath, sizeof(old_name));
	if (err < 0)
		return err == -E2BIG ? -ENAMETOOLONG : err;
	err = copy_string_from_user(new_name, newpath, sizeof(new_name));
	if (err < 0)
		return err == -E2BIG ? -ENAMETOOLONG : err;
	if (!old_name[0] || !new_name[0])
		return -ENOENT;
	err = resolve_task_base(olddirfd, old_name, &old_start, &root);
	if (err)
		return err;
	err = resolve_task_base(newdirfd, new_name, &new_start, &root);
	if (err)
		return err;
	return vfs_rename_path(&old_start, old_name, &new_start, new_name, &root, flags);
}

long sys_getcwd(uintptr_t buf, size_t size)
{
	const struct fs_struct *fs = &task_current()->fs;
	char kbuf[VFS_PATH_MAX];
	size_t limit = size < sizeof(kbuf) ? size : sizeof(kbuf);
	int len = vfs_path_name(&fs->pwd, &fs->root, kbuf, limit);

	if (len < 0)
		return len;
	if (copy_to_user(buf, kbuf, (size_t)len + 1))
		return -EFAULT;
	return len + 1;
}

struct getdents_state {
	struct dir_context ctx;
	uintptr_t u_buf;
	size_t remaining;
	size_t written;
	int err;
};

static bool filldir64(struct dir_context *ctx, const char *name, size_t len,
		      size_t next_pos, u64 ino, unsigned char type)
{
	struct getdents_state *st = container_of(ctx, struct getdents_state, ctx);
	size_t header_len = offsetof(struct minux_dirent64, d_name);
	size_t reclen;
	u8 rec[280];
	struct minux_dirent64 *d = (void *)rec;

	if (len > sizeof(rec) - header_len - 8) {
		st->err = -EINVAL;
		return false;
	}
	reclen = (header_len + len + 1 + 7) & ~7UL;
	if (reclen > st->remaining) {
		if (!st->written)
			st->err = -EINVAL;
		return false;
	}
	memset(rec, 0, reclen);
	d->d_ino = ino;
	d->d_off = (long long)next_pos;
	d->d_reclen = (u16)reclen;
	d->d_type = type;
	memcpy(d->d_name, name, len);
	if (copy_to_user_exact(st->u_buf + st->written, rec, reclen)) {
		if (!st->written)
			st->err = -EFAULT;
		return false;
	}
	st->written += reclen;
	st->remaining -= reclen;
	return true;
}

long sys_getdents64(int fd, uintptr_t dirent, size_t count)
{
	struct file *file = fd_get_file(fd);
	int err;

	if (!file)
		return -EBADF;
	if (!file->inode || !file->inode->lookup || !file->inode->iterate)
		return -ENOTDIR;
	if (count > LONG_MAX)
		return -EINVAL;

	mutex_lock(&file->pos_lock);
	struct getdents_state st = {
		.ctx = { .pos = file->pos, .actor = filldir64 },
		.u_buf = dirent,
		.remaining = count,
	};
	err = vfs_iterate(file, &st.ctx);
	file->pos = st.ctx.pos;
	mutex_unlock(&file->pos_lock);

	if (st.written)
		return (long)st.written;
	if (err)
		return err;
	return st.err;
}

static ssize_t read_to_user(struct file *file, uintptr_t addr, void *buf, size_t count)
{
	//数据分块读入内核栈上的 512 字节临时缓冲区
	ssize_t n = vfs_read_chunk(file, file->pos, buf, count);
	size_t copied;

	if (n <= 0)
		return n;
	copied = n - copy_to_user(addr, buf, n);
	if (!copied)
		return -EFAULT;
	file->pos += copied;
	return (ssize_t)copied;
}

static ssize_t write_from_user(struct file *file, uintptr_t addr, void *buf, size_t count)
{
	size_t copied = count - copy_from_user(buf, addr, count);

	if (!copied)
		return -EFAULT;
	return vfs_write_chunk(file, &file->pos, buf, copied);
}

static long file_io(int fd, uintptr_t addr, size_t count, bool write)
{
	struct file *file = fd_get_file(fd);
	char buf[512];
	size_t done = 0;
	ssize_t n = 0;
	unsigned long irq;

	if (!file || (write && file->access == O_RDONLY) || (!write && file->access == O_WRONLY))
		return -EBADF;
	if (count > LONG_MAX)
		return -EINVAL;
	if (file->inode && file->inode->lookup)
		return -EISDIR;
	if (!count)
		return 0;
	if (file->stream) {
		if (write)
			return file->stream->write(file, addr, count);
		return file->stream->read(file, addr, count);
	}
	/* fork 后一次系统调用的所有分块共同推进同一个偏移。 */
	mutex_lock(&file->pos_lock);
	int err = vfs_io_begin(file, &irq);
	if (err) {
		mutex_unlock(&file->pos_lock);
		return err;
	}
	while (done < count) {
		size_t chunk = count - done;

		if (chunk > sizeof(buf))
			chunk = sizeof(buf);
		if (write)
			n = write_from_user(file, addr + done, buf, chunk);
		else
			n = read_to_user(file, addr + done, buf, chunk);
		if (n <= 0)
			break;
		done += n;
		if ((size_t)n < chunk)
			break;
	}
	vfs_io_end(file, irq);
	mutex_unlock(&file->pos_lock);
	return done ? (long)done : n;
}

long sys_lseek(int fd, ssize_t offset, unsigned int whence)
{
	struct file *file = fd_get_file(fd);
	ssize_t base;
	long res;

	if (!file)
		return -EBADF;
	if (file->stream || !file->inode)
		return -ESPIPE;

	mutex_lock(&file->pos_lock);
	switch (whence) {
	case SEEK_SET:
		base = 0;
		break;
	case SEEK_CUR:
		base = (ssize_t)file->pos;
		break;
	case SEEK_END:
		base = file->snapshot ? (ssize_t)file->snapshot->size : (ssize_t)vfs_inode_size(file->inode);
		break;
	default:
		res = -EINVAL;
		goto out;
	}
	if (offset < 0) {
		u64 back = (u64)(-1 - offset) + 1;

		if (back > (u64)base) {
			res = -EINVAL;
			goto out;
		}
		res = base - (ssize_t)back;
	} else {
		if (offset > LONG_MAX - base) {
			res = -EOVERFLOW;
			goto out;
		}
		res = base + offset;
	}
	file->pos = (size_t)res;
out:
	mutex_unlock(&file->pos_lock);
	return res;
}

long sys_fstat(int fd, uintptr_t statbuf)
{
	struct file *file = fd_get_file(fd);
	struct minux_stat st;
	int err;

	if (!file)
		return -EBADF;
	err = vfs_stat_file(file, &st);
	if (err)
		return err;
	return copy_to_user_exact(statbuf, &st, sizeof(st));
}

long sys_newfstatat(int dirfd, uintptr_t pathname, uintptr_t statbuf, int flags)
{
	char path[VFS_PATH_MAX];
	struct minux_stat st;
	struct path resolved;
	long err;

	if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH))
		return -EINVAL;
	err = copy_string_from_user(path, pathname, sizeof(path));
	if (err < 0)
		return err == -E2BIG ? -ENAMETOOLONG : err;
	if (!path[0]) {
		const struct fs_struct *fs;

		if (!(flags & AT_EMPTY_PATH))
			return -ENOENT;
		if (dirfd != AT_FDCWD)
			return sys_fstat(dirfd, statbuf);
		fs = &task_current()->fs;
		resolved = fs->pwd.mnt ? fs->pwd : (fs->root.mnt ? fs->root : vfs_root);
		if (!resolved.mnt)
			return -EINVAL;
	} else {
		err = vfs_path_at(dirfd, path, 0, &resolved);
		if (err)
			return err;
	}
	err = vfs_stat_path(&resolved, &st);
	if (path[0])
		vfs_path_put(&resolved);
	return err ? err : copy_to_user_exact(statbuf, &st, sizeof(st));
}

long sys_read(int fd, uintptr_t buf, size_t count)
{
	return file_io(fd, buf, count, false);
}

long sys_write(int fd, uintptr_t buf, size_t count)
{
	return file_io(fd, buf, count, true);
}
