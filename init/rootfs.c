#include <minux/block.h>
#include <minux/console.h>
#ifdef CONFIG_USER_TASKS
#include <minux/ext2.h>
#include <minux/procfs.h>
#endif
#include <minux/fs.h>
#include <minux/ramfs.h>

extern const u8 initramfs_start[], initramfs_end[];

#ifdef CONFIG_USER_TASKS
static int mount_disk(const struct path *root, struct block_device *dev)
{
	struct path mountpoint;
	struct inode *disk;
	int err = path_walk(root, root, "/disk", 0, &mountpoint);

	if (err)
		return err;
	err = ext2_mount(dev, &disk);
	if (err)
		return err;
	err = vfs_mount(&mountpoint, disk, ext2_destroy);
	if (err)
		ext2_destroy(disk);
	return err;
}
#endif

int rootfs_init(struct block_device *disk)
{
	struct inode *ramfs;
	struct path root, dev;
	size_t size = (uintptr_t)initramfs_end - (uintptr_t)initramfs_start;
	int err = ramfs_mount(initramfs_start, size, &ramfs);

	if (err)
		return err;
	err = vfs_mount_root(ramfs, ramfs_destroy, &root);
	if (err) {
		ramfs_destroy(ramfs);
		return err;
	}
	err = path_walk(&root, &root, "/dev", 0, &dev);
	if (!err)
		err = ramfs_add_device(dev.dentry->inode, "console", console_get_operations());
#ifdef CONFIG_USER_TASKS
	if (!err)
		err = procfs_mount(&root);
	if (!err && disk)
		err = mount_disk(&root, disk);
#else
	(void)disk;
#endif
	if (err)
		vfs_umount_tree(root.mnt);
	else
		vfs_set_root(&root);
	return err;
}
