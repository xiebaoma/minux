#ifndef _FS_FILE_IO_H
#define _FS_FILE_IO_H

#include <minux/fs.h>

/* fdtable 在 pos_lock 内覆盖整次系统调用，包括全部分块。 */
int vfs_io_begin(const struct file *file, unsigned long *irq);
void vfs_io_end(const struct file *file, unsigned long irq);
ssize_t vfs_read_chunk(const struct file *file, size_t offset, void *buf, size_t count);
ssize_t vfs_write_chunk(struct file *file, size_t *pos, const void *buf, size_t count);

#endif
