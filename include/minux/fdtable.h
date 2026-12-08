#ifndef _MINUX_FDTABLE_H
#define _MINUX_FDTABLE_H

#define FD_MAX 64

#ifndef __ASSEMBLER__
struct file;

struct fdtable {
	struct file *slots[FD_MAX];
};

struct file *fd_get_file(int fd);
/* 成功时 fd 表接管已有的文件引用，失败时仍归调用者。 */
int fd_install(struct file *file);
int file_open_at(int dirfd, const char *path, int flags, struct file **out);
int file_open(const char *path, int flags, struct file **out);
void file_put(struct file *file);
void fdtable_inherit(struct fdtable *child, const struct fdtable *parent);
void fdtable_release(struct fdtable *table);
#endif
#endif
