#ifndef _MINUX_FS_H
#define _MINUX_FS_H

#include <minux/dirent.h>
#include <minux/list.h>
#include <minux/stat.h>
#include <minux/types.h>
#include <minux/spinlock.h>

/* 包括字符串结尾；与 execve 复制用户路径时使用同一个上限。 */
#define VFS_PATH_MAX 128
#define VFS_PIPE_DEV 1UL

struct file;
struct dir_context {
	size_t pos;
	bool (*actor)(struct dir_context *ctx, const char *name, size_t len,
		      size_t next_pos, u64 ino, unsigned char type);
};

/* 流设备和管道直接与用户缓冲区传输，不使用普通文件的位置锁。 */
struct stream_operations {
	ssize_t (*read)(struct file *file, uintptr_t buf, size_t count);
	ssize_t (*write)(struct file *file, uintptr_t buf, size_t count);
	long (*ioctl)(struct file *file, unsigned int cmd, uintptr_t arg);
	void (*stat)(struct file *file, struct minux_stat *out);
	void (*release)(struct file *file);
};

/* 只描述文件本身；名字与层次关系由 dentry 表达。 */
struct inode {
	const struct stream_operations *stream;
	u64 ino;
	unsigned int mode;
	unsigned int nlink;
	size_t size;
	/* 目录提供 lookup 和 iterate，普通文件提供 read。节点在挂载期间保持有效。 */
	int (*lookup)(const struct inode *dir, const char *name, size_t len,
		      struct inode **out);
	int (*iterate)(const struct inode *dir, struct dir_context *ctx);
	/* 创建空的普通文件。 */
	int (*create)(struct inode *dir, const char *name, size_t len, struct inode **out);
	/* 截短为零字节，成功返回 0，失败返回负错误码。 */
	int (*truncate)(struct inode *node);
	void (*getattr)(const struct inode *node, struct minux_stat *out);
	ssize_t (*write)(struct inode *node, size_t offset, const void *buf, size_t count);
	ssize_t (*read)(const struct inode *node, size_t offset, void *buf, size_t count);
};

/*
 * 目录项把名字绑定到 inode。与 inode 一样常驻：首次查找时创建，
 * 随所属挂载一起释放，期间指针始终有效，因此不需要引用计数。
 */
struct dentry {
	struct inode *inode;
	struct dentry *parent;		/* 文件系统根为 NULL。 */
	struct list_head children;	/* 已缓存的子目录项。 */
	struct list_head sibling;	/* 挂在父目录项 children 上的节点。 */
	size_t namelen;
	unsigned int mounted;		/* 以此目录项为挂载点的挂载数。 */
	char name[];
};

/* 一个文件系统实例在名字空间中的一次挂载。 */
struct vfsmount {
	unsigned long dev;		/* 挂载实例的设备标识，用于区分不同挂载的 ino。 */
	struct dentry *root;		/* 该文件系统的根目录项。 */
	struct dentry *mountpoint;	/* 父挂载中的挂载点，根挂载为 NULL。 */
	struct vfsmount *parent;	/* 根挂载为 NULL。 */
	struct list_head mounts;	/* 挂载在本实例之下的子挂载。 */
	struct list_head child;		/* 挂在父挂载 mounts 上的节点。 */
	void (*release)(struct inode *root);
};

/* 名字空间中的位置：同一 dentry 经不同挂载可见时，以 mnt 区分。 */
struct path {
	struct vfsmount *mnt;
	struct dentry *dentry;
};

/* 任务持有的根目录与当前工作目录，fork 时按值继承。 */
struct fs_struct {
	struct path root;
	struct path pwd;
};

/* inode 由挂载持有；fd 表持有打开文件的引用，fork 后共享 pos。 */
struct file {
	const struct stream_operations *stream;
	void *private_data;
	struct path path;
	struct inode *inode;
	size_t pos;
	unsigned int refs;
	int access;
	int flags;
	struct spinlock pos_lock;
};

/* 当前发布的根；root_inode 是 vfs_root.dentry->inode 的兼容别名。 */
extern struct path vfs_root;
extern struct inode *root_inode;
struct block_device;
/* 构建新的名字空间，成功后发布为 vfs_root；失败时保留原来的根。 */
int rootfs_init(struct block_device *disk);

/*
 * 以 root 为根的文件系统建立根挂载。成功后挂载接管 root，
 * 卸载时调用 release；失败时 root 仍归调用者。
 */
int vfs_mount_root(struct inode *root, void (*release)(struct inode *), struct path *out);
/* 把 root 挂到 mountpoint 上，所有权约定同 vfs_mount_root。 */
int vfs_mount(const struct path *mountpoint, struct inode *root, void (*release)(struct inode *));
/* 卸载 mnt 及其下所有挂载，释放目录项并调用各自的 release。 */
void vfs_umount_tree(struct vfsmount *mnt);
void vfs_set_root(const struct path *root);

/*
 * 绝对路径从 root 开始，相对路径从 start 开始；".." 不越过 root。
 * flags 只识别 O_CREAT 和 O_EXCL。成功时 out 指向常驻的目录项。
 */
int path_walk(const struct path *start, const struct path *root, const char *path, int flags,
	      struct path *out);
/* 写出 path 相对 root 的绝对路径，返回不含结尾 NUL 的长度；空间不足返回 -ERANGE。 */
int vfs_path_name(const struct path *path, const struct path *root, char *buf, size_t size);
/* 按当前任务的 root/pwd 或 dirfd 解析路径；dirfd 非目录返回 -ENOTDIR，无效返回 -EBADF。 */
int vfs_path_at(int dirfd, const char *path, int flags, struct path *out);
int user_path_at(int dirfd, uintptr_t u_path, int flags, struct path *out);
/* 按给定的起点和根打开文件或只读目录（支持 O_DIRECTORY），成功时初始化 *out。 */
int vfs_open_path(const struct path *start, const struct path *root, const char *path,
		  int flags, struct file *out);
/* 从 ctx->pos 开始枚举已打开的目录，挂载点子项统一报告为 DT_DIR。 */
int vfs_iterate(struct file *file, struct dir_context *ctx);
void vfs_stat_path(const struct path *path, struct minux_stat *out);
int vfs_stat_file(struct file *file, struct minux_stat *out);
size_t vfs_inode_size(const struct inode *node);
ssize_t vfs_file_write(struct file *file, size_t *pos, const void *buf, size_t count);

/*
 * 兼容接口：只接受绝对路径。root 是当前根 inode 时使用常驻名字空间；
 * 其他文件系统根（如尚未挂载的私有实例）使用调用期间的临时目录项。
 */
int vfs_lookup(struct inode *root, const char *path, struct inode **out);
int vfs_open(struct inode *root, const char *path, struct file *out);
int vfs_open_flags(struct inode *root, const char *path, int flags, struct file *out);
ssize_t vfs_write_at(struct file *file, size_t offset, const void *buf, size_t count);
ssize_t vfs_read_at(const struct file *file, size_t offset, void *buf, size_t count);

#endif
