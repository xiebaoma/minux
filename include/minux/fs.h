#ifndef _MINUX_FS_H
#define _MINUX_FS_H

#include <minux/dirent.h>
#include <minux/hash.h>
#include <minux/list.h>
#include <minux/mutex.h>
#include <minux/stat.h>
#include <minux/types.h>
#include <minux/spinlock.h>

/* 包括字符串结尾；与 execve 复制用户路径时使用同一个上限。 */
#define VFS_PATH_MAX 128
#define VFS_PIPE_DEV 1UL
#define DNAME_INLINE_LEN 32

struct file;
struct poll_table;
struct file_snapshot {
	size_t size;
	char data[];
};

struct dir_context {
	size_t pos;
	bool (*actor)(struct dir_context *ctx, const char *name, size_t len,
		      size_t next_pos, u64 ino, unsigned char type);
};

/* 流设备和管道直接与用户缓冲区传输，不使用普通文件的位置锁。 */
struct stream_operations {
	ssize_t (*read)(struct file *file, uintptr_t buf, size_t count);
	ssize_t (*write)(struct file *file, uintptr_t buf, size_t count);
	unsigned int (*poll)(struct file *file, struct poll_table *table);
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
	unsigned int open_refs;
	size_t size;
	/* 目录提供 lookup 和 iterate，普通文件提供 read。 */
	int (*lookup)(const struct inode *dir, const char *name, size_t len,
		      struct inode **out);
	int (*iterate)(const struct inode *dir, struct dir_context *ctx);
	/* 动态查找返回由单个目录项持有的 inode，失效后由 evict 回收。 */
	bool (*revalidate)(const struct inode *node);
	/* 生成打开文件拥有的数据，关闭文件时由 VFS 释放。 */
	int (*snapshot)(const struct inode *node, struct file_snapshot **out);
	/* 可睡眠挂载的 create 同时查找已有名字，created 区分新建和命中。 */
	int (*create)(struct inode *dir, const char *name, size_t len, struct inode **out,
		      bool *created);
	int (*mkdir)(struct inode *dir, const char *name, size_t len,
		     unsigned int mode, struct inode **out);
	int (*unlink)(struct inode *dir, const char *name, size_t len, struct inode *target);
	int (*rmdir)(struct inode *dir, const char *name, size_t len, struct inode *target);
	int (*rename)(struct inode *old_dir, const char *old_name, size_t old_len,
		      struct inode *new_dir, const char *new_name, size_t new_len,
		      struct inode *source, struct inode *target);
	/* 截短为零字节，成功返回 0，失败返回负错误码。 */
	int (*truncate)(struct inode *node);
	/* nlink 与 open_refs 均归零时由 VFS 触发底层回收。 */
	void (*evict)(struct inode *node);
	void (*getattr)(const struct inode *node, struct minux_stat *out);
	ssize_t (*write)(struct inode *node, size_t offset, const void *buf, size_t count);
	ssize_t (*read)(const struct inode *node, size_t offset, void *buf, size_t count);
};

/*
 * 目录项把名字绑定到 inode。名字在挂载树中时由父目录项持有 1 个引用，
 * 打开文件与任务 fs_struct 额外持有引用；摘除后待全部引用归零再释放。
 */
struct dentry {
	struct inode *inode;
	struct dentry *parent;		/* 文件系统根为 NULL，非根节点持有父节点引用。 */
	struct list_head children;	/* 已缓存的子目录项。 */
	struct list_head sibling;	/* 挂在父目录项 children 上的节点。 */
	struct hash_node hash_node;	/* 全局名字索引，挂载根不入桶。 */
	char *name;
	size_t namelen;
	unsigned int refs;
	unsigned int mounted;		/* 以此目录项为挂载点的挂载数。 */
	u32 hash;			/* 父目录项和名字的哈希值。 */
	bool hashed;			/* 是否仍挂在有效名字空间树上。 */
	char iname[DNAME_INLINE_LEN];
};

/* 一个文件系统实例在名字空间中的一次挂载。 */
struct vfsmount {
	struct mutex *op_lock;		/* 借用实例锁，NULL 表示回调不睡眠。 */
	const bool *failed;		/* 实例冻结后禁止使用缓存中的旧名字。 */
	unsigned int users;		/* 路径、打开文件及等待实例锁的任务。 */
	unsigned long dev;		/* 挂载实例的设备标识，用于区分不同挂载的 ino。 */
	struct dentry *root;		/* 该文件系统的根目录项。 */
	struct dentry *mountpoint;	/* 父挂载中的挂载点，根挂载为 NULL。 */
	struct vfsmount *parent;	/* 根挂载为 NULL。 */
	struct list_head mounts;	/* 挂载在本实例之下的子挂载。 */
	struct list_head child;		/* 挂在父挂载 mounts 上的节点。 */
	int (*sync)(struct inode *root);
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
	struct file_snapshot *snapshot;
	unsigned int refs;
	int access;
	int flags; /* 共享的文件状态标志，访问模式单独保存在 access。 */
	struct mutex pos_lock;
};

/* 当前发布的根；root_inode 是 vfs_root.dentry->inode 的兼容别名。 */
extern struct path vfs_root;
extern struct inode *root_inode;

/* 构建新的名字空间，成功后发布为 vfs_root；失败时保留原来的根。 */
int rootfs_init(void);

/*
 * 以 root 为根的文件系统建立根挂载。成功后挂载接管 root，
 * 卸载时调用 release；失败时 root 仍归调用者。
 */
int vfs_mount_root(struct inode *root, void (*release)(struct inode *), struct path *out);
/* 把 root 挂到 mountpoint 上，所有权约定同 vfs_mount_root。 */
int vfs_mount(const struct path *mountpoint, struct inode *root, void (*release)(struct inode *));
int vfs_mount_with_lock(const struct path *mountpoint, struct inode *root,
			int (*sync)(struct inode *), void (*release)(struct inode *),
			struct mutex *lock, const bool *failed);
/* 遍历已挂载文件系统并执行可选同步回调，不在 VFS 自旋锁内执行 I/O。 */
int vfs_sync_all(void);
/* 从挂载根或普通目录中摘除已缓存的动态子树。 */
void vfs_invalidate_child(const struct path *dir, const char *name, size_t len);
/* 卸载 mnt 及其下所有挂载，释放目录项并调用各自的 release。 */
void vfs_umount_tree(struct vfsmount *mnt);
/* 单核关中断调用，返回后不再调度。 */
void vfs_shutdown_begin(void);
void vfs_set_root(const struct path *root);
void vfs_fs_init_root(struct fs_struct *fs);
void vfs_fs_clone(struct fs_struct *dst, const struct fs_struct *src);
void vfs_fs_set_pwd(struct fs_struct *fs, const struct path *pwd);
void vfs_fs_release(struct fs_struct *fs);

/*
 * 绝对路径从 root 开始，相对路径从 start 开始；".." 不越过 root。
 * flags 只识别 O_CREAT 和 O_EXCL。成功时 out 借用目录项，动态项在失效时可被摘除。
 */
int path_walk(const struct path *start, const struct path *root, const char *path, int flags,
	      struct path *out);
/* 写出 path 相对 root 的绝对路径，返回不含结尾 NUL 的长度；空间不足返回 -ERANGE。 */
int vfs_path_name(const struct path *path, const struct path *root, char *buf, size_t size);
/* 系统调用跨临界区持有路径引用，成功后须用 vfs_path_put 归还。 */
int vfs_walk_get(const struct path *start, const struct path *root, const char *name,
		 int flags, struct path *out);
void vfs_path_put(struct path *path);
/* 以下两个接口成功后均须 vfs_path_put。按任务的 root/pwd 或 dirfd 解析路径；dirfd 非目录返回 -ENOTDIR，无效返回 -EBADF。 */
int vfs_path_at(int dirfd, const char *path, int flags, struct path *out);
int user_path_at(int dirfd, uintptr_t u_path, int flags, struct path *out);
/* 按给定的起点和根打开文件或只读目录（支持 O_DIRECTORY），成功时初始化 *out。 */
int vfs_open_path(const struct path *start, const struct path *root, const char *path,
		  int flags, struct file *out);
void vfs_close(struct file *file);
int vfs_mkdir_path(const struct path *start, const struct path *root,
		   const char *path, unsigned int mode);
int vfs_unlink_path(const struct path *start, const struct path *root,
		    const char *path, int flags);
int vfs_rename_path(const struct path *old_start, const char *old_path,
		    const struct path *new_start, const char *new_path,
		    const struct path *root, unsigned int flags);
/* 从 ctx->pos 开始枚举已打开的目录，挂载点子项统一报告为 DT_DIR。 */
int vfs_iterate(struct file *file, struct dir_context *ctx);
int vfs_stat_path(const struct path *path, struct minux_stat *out);
int vfs_stat_file(struct file *file, struct minux_stat *out);
void vfs_publish_size(struct inode *node, size_t size);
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
