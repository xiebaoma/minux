#include <minux/errno.h>
#include <minux/fcntl.h>
#include <minux/fs.h>
#include <minux/limits.h>
#include <minux/slab.h>
#include <minux/string.h>
#include <minux/syscall.h>
#include <minux/task.h>
#include <minux/uaccess.h>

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
		if (table->slots[fd]) {
			file_put(table->slots[fd]);
			table->slots[fd] = NULL;
		}
	}
}

struct file *fd_get_file(int fd)
{
	if (fd < 0 || fd >= FD_MAX)
		return NULL;
	return task_current()->files.slots[fd];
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
	return path_walk(&start, &root, path, flags, out);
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
	for (fd = 0; fd < FD_MAX && table->slots[fd]; fd++)
		;
	if (fd == FD_MAX)
		return -EMFILE;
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
		return -ENOTDIR;
	task_current()->fs.pwd = path;
	return 0;
}

long sys_fchdir(int fd)
{
	struct file *file = fd_get_file(fd);

	if (!file)
		return -EBADF;
	if (!file->inode || !file->inode->lookup || !file->path.mnt)
		return -ENOTDIR;
	task_current()->fs.pwd = file->path;
	return 0;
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

static ssize_t read_to_user(struct file *file, uintptr_t addr, void *buf, size_t count)
{
	ssize_t n = vfs_read_at(file, file->pos, buf, count);
	size_t copied;

	if (n <= 0)
		return n;
	copied = n - copy_to_user(addr, buf, n);
	return copied ? (ssize_t)copied : -EFAULT;
}

static ssize_t write_from_user(struct file *file, uintptr_t addr, void *buf, size_t count)
{
	size_t copied = count - copy_from_user(buf, addr, count);

	if (!copied)
		return -EFAULT;
	return vfs_write_at(file, file->pos, buf, copied);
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
	irq = spin_lock_irqsave(&file->pos_lock);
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
		file->pos += n;
		if ((size_t)n < chunk)
			break;
	}
	spin_unlock_irqrestore(&file->pos_lock, irq);
	return done ? (long)done : n;
}

long sys_read(int fd, uintptr_t buf, size_t count)
{
	return file_io(fd, buf, count, false);
}

long sys_write(int fd, uintptr_t buf, size_t count)
{
	return file_io(fd, buf, count, true);
}
