#include <minux/buddy.h>
#include <minux/container_of.h>
#include <minux/errno.h>
#include <minux/fcntl.h>
#include <minux/page.h>
#include <minux/limits.h>
#include <minux/ramfs.h>
#include <minux/sprintf.h>
#include <minux/string.h>
#include "test.h"

struct recorded_entry {
	char name[16];
	u64 ino;
	unsigned char type;
};

struct collect_state {
	struct dir_context ctx;
	struct recorded_entry entries[16];
	size_t count;
	size_t stop_at;
};

static bool collect_actor(struct dir_context *ctx, const char *name, size_t len,
			  size_t next_pos, u64 ino, unsigned char type)
{
	struct collect_state *st = container_of(ctx, struct collect_state, ctx);

	(void)next_pos;
	if (st->count >= st->stop_at || st->count >= sizeof(st->entries) / sizeof(st->entries[0]) ||
	    len >= sizeof(st->entries[0].name))
		return false;
	memcpy(st->entries[st->count].name, name, len);
	st->entries[st->count].name[len] = '\0';
	st->entries[st->count].ino = ino;
	st->entries[st->count].type = type;
	st->count++;
	return true;
}

static bool same_entries(const struct collect_state *a, const struct collect_state *b)
{
	if (a->count != b->count)
		return false;
	for (size_t i = 0; i < a->count; i++) {
		if (a->entries[i].ino != b->entries[i].ino ||
		    a->entries[i].type != b->entries[i].type ||
		    strcmp(a->entries[i].name, b->entries[i].name))
			return false;
	}
	return true;
}

static const struct recorded_entry *find_recorded(const struct collect_state *st, const char *name)
{
	for (size_t i = 0; i < st->count; i++)
		if (!strcmp(st->entries[i].name, name))
			return &st->entries[i];
	return NULL;
}

static void test_iterate_rootfs(void)
{
	struct file dir, dev_dir, reg, tty;
	struct inode *init_inode, *tty_inode;
	struct collect_state all = { .ctx = { .actor = collect_actor }, .stop_at = 16 };
	struct collect_state batched = { .ctx = { .actor = collect_actor } };
	struct collect_state dev_entries = { .ctx = { .actor = collect_actor }, .stop_at = 8 };
	size_t cursor = 0;

	check(!vfs_open_path(&vfs_root, &vfs_root, "/init", O_RDONLY, &reg) &&
	      !vfs_open_path(&vfs_root, &vfs_root, "/dev/console", O_RDONLY, &tty) &&
	      vfs_iterate(&reg, &all.ctx) == -ENOTDIR &&
	      vfs_iterate(&tty, &all.ctx) == -ENOTDIR,
	      "vfs: iterate rejects regular files and character devices with ENOTDIR");

	if (vfs_open_path(&vfs_root, &vfs_root, "/", O_RDONLY | O_DIRECTORY, &dir)) {
		check(false, "ramfs: open root directory for iteration");
		return;
	}
	check(!vfs_iterate(&dir, &all.ctx) && all.count >= 6 &&
	      !strcmp(all.entries[0].name, ".") && all.entries[0].type == DT_DIR &&
	      all.entries[0].ino == root_inode->ino &&
	      !strcmp(all.entries[1].name, "..") && all.entries[1].type == DT_DIR &&
	      all.entries[1].ino == root_inode->ino,
	      "ramfs: synthesize . and .. ahead of children");
	const struct recorded_entry *disk_ent = find_recorded(&all, "disk");
	const struct recorded_entry *init_ent = find_recorded(&all, "init");
	check(disk_ent && disk_ent->type == DT_DIR && disk_ent->ino != 0 &&
	      init_ent && init_ent->type == DT_REG &&
	      !vfs_lookup(root_inode, "/init", &init_inode) &&
	      S_ISREG(init_inode->mode) && init_ent->ino == init_inode->ino,
	      "ramfs: report mountpoint as directory and match regular file ino");

	for (unsigned int guard = 0; guard < 20; guard++) {
		size_t before_count = batched.count;

		batched.ctx.pos = cursor;
		batched.stop_at = before_count + 1;
		if (vfs_iterate(&dir, &batched.ctx)) {
			batched.count = 0;
			break;
		}
		cursor = batched.ctx.pos;
		if (batched.count == before_count)
			break;
	}
	size_t eof_before = batched.count;
	batched.ctx.pos = cursor;
	batched.stop_at = eof_before + 1;
	check(same_entries(&all, &batched) &&
	      !vfs_iterate(&dir, &batched.ctx) && batched.count == eof_before,
	      "ramfs: single-entry batched iteration matches full listing and stops at EOF");

	check(!vfs_open_path(&vfs_root, &vfs_root, "/dev", O_RDONLY | O_DIRECTORY, &dev_dir) &&
	      !vfs_iterate(&dev_dir, &dev_entries.ctx) &&
	      !vfs_lookup(root_inode, "/dev/console", &tty_inode) &&
	      S_ISCHR(tty_inode->mode) &&
	      find_recorded(&dev_entries, "console") &&
	      find_recorded(&dev_entries, "console")->type == DT_CHR &&
	      find_recorded(&dev_entries, "console")->ino == tty_inode->ino,
	      "ramfs: report stream device entries as DT_CHR");
}

static void test_path_objects(void)
{
	struct path sh, again, pipes, disk, disk_bin, child, pattern, up;
	struct inode *pattern_inode;
	char namebuf[32];

	check(!path_walk(NULL, &vfs_root, "/bin/sh", 0, &sh) &&
	      !path_walk(NULL, &vfs_root, "/bin/sh", 0, &again) &&
	      sh.mnt == again.mnt && sh.dentry == again.dentry &&
	      !path_walk(NULL, &vfs_root, "/test/pipes", 0, &pipes),
	      "vfs: cache positive dentries in the mounted namespace");
	check(!path_walk(&vfs_root, &vfs_root, "/disk", 0, &disk) &&
	      disk.mnt != vfs_root.mnt && disk.mnt->parent == vfs_root.mnt &&
	      disk.dentry == disk.mnt->root,
	      "vfs: step into child vfsmount at mountpoint");
	check(!path_walk(&vfs_root, &vfs_root, "/disk/..", 0, &up) &&
	      up.mnt == vfs_root.mnt && up.dentry == vfs_root.dentry &&
	      !path_walk(&vfs_root, &vfs_root, "/disk/bin/../..", 0, &up) &&
	      up.mnt == vfs_root.mnt && up.dentry == vfs_root.dentry,
	      "vfs: .. crosses mount root back to the parent mount");
	check(!path_walk(&disk, &vfs_root, "bin", 0, &disk_bin) &&
	      !path_walk(&disk_bin, &vfs_root, ".", 0, &up) &&
	      up.mnt == disk_bin.mnt && up.dentry == disk_bin.dentry &&
	      !path_walk(&disk_bin, &vfs_root, "child", 0, &child) &&
	      child.mnt == disk_bin.mnt && child.dentry->parent == disk_bin.dentry &&
	      !path_walk(&disk_bin, &vfs_root, "../..", 0, &up) &&
	      up.mnt == vfs_root.mnt && up.dentry == vfs_root.dentry &&
	      !path_walk(&disk_bin, &vfs_root, "../../bin/sh", 0, &up) &&
	      up.mnt == sh.mnt && up.dentry == sh.dentry &&
	      !path_walk(&disk_bin, &vfs_root, "../share/probe/pattern", 0, &pattern) &&
	      !vfs_lookup(root_inode, "/disk/share/probe/pattern", &pattern_inode) &&
	      pattern.dentry->inode == pattern_inode,
	      "vfs: resolve relative paths within and across mounts");
	check(!path_walk(&disk_bin, &disk, "../../..", 0, &up) &&
	      up.mnt == disk.mnt && up.dentry == disk.dentry,
	      "vfs: .. stops at the supplied root path");
	check(path_walk(&sh, &vfs_root, ".", 0, &up) == -ENOTDIR &&
	      path_walk(&sh, &vfs_root, "sub", 0, &up) == -ENOTDIR &&
	      path_walk(NULL, &vfs_root, "bin", 0, &up) == -EINVAL &&
	      path_walk(&vfs_root, &vfs_root, "", 0, &up) == -ENOENT,
	      "vfs: reject invalid relative start, non-directory start and empty path");
	check(vfs_path_name(&vfs_root, &vfs_root, namebuf, sizeof(namebuf)) == 1 &&
	      !strcmp(namebuf, "/") &&
	      vfs_path_name(&disk, &vfs_root, namebuf, sizeof(namebuf)) == 5 &&
	      !strcmp(namebuf, "/disk") &&
	      vfs_path_name(&disk_bin, &vfs_root, namebuf, sizeof(namebuf)) == 9 &&
	      !strcmp(namebuf, "/disk/bin") &&
	      vfs_path_name(&child, &vfs_root, namebuf, sizeof(namebuf)) == 15 &&
	      !strcmp(namebuf, "/disk/bin/child"),
	      "vfs: reconstruct absolute paths across dentries and mounts");
	check(vfs_path_name(&disk, &disk, namebuf, sizeof(namebuf)) == 1 &&
	      !strcmp(namebuf, "/") &&
	      vfs_path_name(&child, &disk, namebuf, sizeof(namebuf)) == 10 &&
	      !strcmp(namebuf, "/bin/child") &&
	      vfs_path_name(&sh, &disk, namebuf, sizeof(namebuf)) == -ENOENT &&
	      vfs_path_name(&disk_bin, &vfs_root, namebuf, 10) == 9 &&
	      !strcmp(namebuf, "/disk/bin"),
	      "vfs: enforce root boundary and exact buffer fit when reconstructing paths");
	namebuf[0] = '!';
	check(vfs_path_name(&disk_bin, &vfs_root, namebuf, 9) == -ERANGE &&
	      namebuf[0] == '!' &&
	      vfs_path_name(&vfs_root, &vfs_root, namebuf, 1) == -ERANGE &&
	      namebuf[0] == '!' &&
	      vfs_path_name(&vfs_root, &vfs_root, NULL, 0) == -ERANGE,
	      "vfs: reject undersized path buffers without clobbering contents");

	struct file dir_file, reg_file;
	check(!vfs_open_path(&vfs_root, &vfs_root, "/disk/bin", O_RDONLY, &dir_file) &&
	      dir_file.path.mnt == disk_bin.mnt && dir_file.path.dentry == disk_bin.dentry &&
	      !vfs_open_path(&disk, &vfs_root, "bin", O_RDONLY | O_DIRECTORY, &dir_file) &&
	      vfs_read_at(&dir_file, 0, namebuf, 1) == -EISDIR &&
	      vfs_write_at(&dir_file, 0, "x", 1) == -EBADF &&
	      vfs_open_path(&vfs_root, &vfs_root, "/disk/bin", O_WRONLY, &dir_file) == -EISDIR &&
	      vfs_open_path(&vfs_root, &vfs_root, "/tmp", O_RDWR, &dir_file) == -EISDIR &&
	      vfs_open_path(&vfs_root, &vfs_root, "/tmp", O_RDONLY | O_CREAT, &dir_file) == -EISDIR &&
	      vfs_open_path(&vfs_root, &vfs_root, "/init", O_RDONLY | O_DIRECTORY, &reg_file) == -ENOTDIR &&
	      vfs_open_path(&vfs_root, &vfs_root, "/tmp/no-dir", O_RDONLY | O_CREAT | O_DIRECTORY,
			    &reg_file) == -EINVAL &&
	      vfs_open_path(&vfs_root, &vfs_root, "/tmp/no-dir", O_RDONLY, &reg_file) == -ENOENT,
	      "vfs: open directories read-only and enforce O_DIRECTORY and EISDIR");

	struct minux_stat root_st, disk_st, bin_st, pat_st, pat_fst, tty_st;
	struct path tty_path;
	struct file pat_file, tty_file;
	vfs_stat_path(&vfs_root, &root_st);
	vfs_stat_path(&disk, &disk_st);
	vfs_stat_path(&disk_bin, &bin_st);
	vfs_stat_path(&pattern, &pat_st);
	check(root_st.st_dev > VFS_PIPE_DEV && disk_st.st_dev > VFS_PIPE_DEV &&
	      root_st.st_dev != disk_st.st_dev && disk_st.st_dev == bin_st.st_dev &&
	      S_ISDIR(root_st.st_mode) && root_st.st_nlink >= 6 &&
	      S_ISDIR(disk_st.st_mode) && disk_st.st_ino == 2 && disk_st.st_nlink == 5 &&
	      S_ISDIR(bin_st.st_mode) && bin_st.st_nlink == 2 && bin_st.st_blksize == 1024,
	      "stat: report distinct mount devices and directory link counts across ramfs and ext2");
	check(!vfs_open_path(&vfs_root, &vfs_root, "/disk/share/probe/pattern", O_RDONLY, &pat_file) &&
	      !vfs_stat_file(&pat_file, &pat_fst) &&
	      pat_st.st_dev == disk_st.st_dev && pat_st.st_ino == pattern_inode->ino &&
	      S_ISREG(pat_st.st_mode) && pat_st.st_nlink == 1 &&
	      pat_st.st_size == 17 * 1024 + 37 && pat_st.st_blksize == 1024 &&
	      pat_st.st_blocks == 38 && pat_st.st_mtime == 1700000000L &&
	      !memcmp(&pat_st, &pat_fst, sizeof(pat_st)),
	      "stat: match path and open-file metadata including ext2 blocks and timestamps");
	check(!path_walk(&vfs_root, &vfs_root, "/dev/console", 0, &tty_path) &&
	      !vfs_open_path(&vfs_root, &vfs_root, "/dev/console", O_RDWR, &tty_file) &&
	      (vfs_stat_path(&tty_path, &tty_st), S_ISCHR(tty_st.st_mode)) &&
	      tty_st.st_dev == root_st.st_dev && tty_st.st_nlink == 1 &&
	      tty_st.st_size == 0 && tty_st.st_blocks == 0,
	      "stat: report character device mode and mount device for /dev/console");
}

void test_rootfs(void)
{
	struct inode *node;
	struct file file;
	char path[VFS_PATH_MAX + 1], buf[8];

	check(!vfs_open_flags(root_inode, "/dev/console", O_WRONLY, &file) &&
	      vfs_write_at(&file, 0, "x", 1) == -ESPIPE &&
	      !vfs_open_flags(root_inode, "/dev/console", O_RDONLY, &file) &&
	      !vfs_open_flags(root_inode, "/dev/console", O_RDWR, &file) &&
	      file.stream && file.stream->read && file.stream->write,
	      "console: open the TTY for input, output or both");
	check(!vfs_lookup(root_inode, "/../../", &node) && node == root_inode,
	      "vfs: .. at root stays at root");
	check(vfs_open(root_inode, "/bin", &file) == -EISDIR &&
	      vfs_open(root_inode, "/init/", &file) == -ENOTDIR &&
	      vfs_open(root_inode, "/init/../bin", &file) == -ENOTDIR,
	      "vfs: require directories for intermediate components and trailing slash");
	check(vfs_open(root_inode, "/bin/chil", &file) == -ENOENT &&
	      vfs_open(root_inode, "", &file) == -ENOENT &&
	      vfs_open(root_inode, "init", &file) == -EINVAL,
	      "vfs: lookup uses whole components and absolute paths");
	memset(path, '/', sizeof(path) - 1);
	path[sizeof(path) - 1] = 0;
	check(vfs_lookup(root_inode, path, &node) == -ENAMETOOLONG, "vfs: enforce path limit");
	path[VFS_PATH_MAX - 1] = 0;
	check(!vfs_lookup(root_inode, path, &node) && node == root_inode,
	      "vfs: accept the longest supported path");

	int err = vfs_open(root_inode, "//bin/./../test//truncated", &file);
	check(!err, "vfs: walk nested directories in the boot archive");
	if (err)
		return;
	memset(buf, '-', sizeof(buf));
	check(file.inode->size == 4 && vfs_read_at(&file, 1, buf, sizeof(buf)) == 3 &&
	      !memcmp(buf, "ELF-", 4), "ramfs: short read at EOF preserves the rest of the buffer");
	check(vfs_read_at(&file, 4, buf, 1) == 0 &&
	      vfs_read_at(&file, SIZE_MAX, buf, sizeof(buf)) == 0 &&
	      vfs_read_at(&file, 1, buf, 0) == 0,
	      "ramfs: EOF, oversized offset and zero length");
	check(vfs_read_at(&file, 0, buf, 2) == 2 && !memcmp(buf, "\177E", 2),
	      "ramfs: reads use the supplied offset");
	test_path_objects();
	test_iterate_rootfs();
}

/* 小型独立样本可精确截断在头、名字、数据或对齐区。 */
static size_t member(u8 *dst, const char *name, unsigned int mode, const char *data)
{
	unsigned int namesize = strlen(name) + 1, size = strlen(data);
	size_t start = (110 + namesize + 3) & ~3UL;
	size_t end = (start + size + 3) & ~3UL;

	memset(dst, 0, end);
	snprintf((char *)dst, 111,
		 "07070100000001%08x00000000000000000000000100000000%08x"
		 "00000000000000000000000000000000%08x00000000", mode, size, namesize);
	memcpy(dst + 110, name, namesize);
	memcpy(dst + start, data, size);
	return end;
}

static void expect_rejected(const u8 *data, size_t size, int expected, const char *why)
{
	u64 before = buddy_free_pages();
	struct inode *root = NULL;
	int err = ramfs_mount(data, size, &root);

	check(err == expected && !root && buddy_free_pages() == before, why);
	if (!err)
		ramfs_destroy(root);
}

static void test_writable_tree(struct inode *root)
{
	struct file writer, reader, other;
	char buf[8];
	int err = vfs_open_flags(root, "/d/f", O_RDWR, &writer);

	check(!err, "ramfs: open an archive-backed file for writing");
	if (err)
		return;
	err = vfs_open(root, "/d/f", &reader);
	check(!err, "ramfs: open an independent reader");
	if (err)
		return;
	check(vfs_write_at(&writer, 1, "X", 1) == 1 &&
	      vfs_read_at(&reader, 0, buf, sizeof(buf)) == 3 && !memcmp(buf, "aXc", 3),
	      "ramfs: preserve archive data around an overwrite and publish it to other opens");
	check(vfs_open_flags(root, "/d/f", O_CREAT | O_EXCL, &other) == -EEXIST &&
	      vfs_open_flags(root, "/d/f", O_RDONLY | O_TRUNC, &other) == -EINVAL &&
	      vfs_open_flags(root, "/absent/f", O_CREAT, &other) == -ENOENT &&
	      vfs_open_flags(root, "/d/new/", O_CREAT, &other) == -ENOENT &&
	      vfs_open_flags(root, "/d/new", 0x40000000 | O_CREAT, &other) == -EINVAL &&
	      vfs_open(root, "/d/new", &other) == -ENOENT,
	      "open: invalid flags and paths leave the tree unchanged");
	struct test_held_page *held = test_hold_all_but(0);
	ssize_t n = vfs_write_at(&writer, PAGE_SIZE, "!", 1);
	test_release_held(held);
	check(n == -ENOMEM && reader.inode->size == 3 &&
	      vfs_read_at(&reader, 0, buf, 3) == 3 && !memcmp(buf, "aXc", 3),
	      "ramfs: failed growth preserves previous length and contents");
	check(!vfs_open_flags(root, "/d/f", O_WRONLY | O_TRUNC, &other) &&
	      !vfs_read_at(&reader, 0, buf, 1) && vfs_write_at(&writer, 3, "z", 1) == 1 &&
	      vfs_read_at(&reader, 0, buf, 4) == 4 && !memcmp(buf, "\0\0\0z", 4),
	      "ramfs: truncation is visible to existing opens and later writes zero the gap");

	char name[] = "/d/new";
	err = vfs_open_flags(root, name, O_RDWR | O_CREAT | O_EXCL, &other);
	check(!err, "open: exclusively create a regular file");
	if (!err) {
		size_t pos = 0;
		struct minux_stat st;

		name[3] = 'X';
		check(!vfs_open(root, "/d/new", &reader) && !reader.inode->size &&
		      vfs_write_at(&other, 0, "n", 1) == 1 &&
		      vfs_read_at(&reader, 0, buf, 1) == 1 && buf[0] == 'n',
		      "ramfs: created inode owns its name and remains visible across opens");
		check(!vfs_open_flags(root, "/d/new", O_RDWR | O_APPEND, &writer) &&
		      vfs_file_write(&writer, &pos, "ext", 3) == 3 && pos == 4 &&
		      vfs_inode_size(writer.inode) == 4 && !vfs_stat_file(&writer, &st) &&
		      st.st_size == 4 && st.st_blocks == 1 &&
		      vfs_read_at(&reader, 0, buf, 4) == 4 && !memcmp(buf, "next", 4),
		      "vfs: O_APPEND writes at current EOF and updates size and stat blocks");
	}

	struct path priv_root;
	if (!vfs_mount_root(root, NULL, &priv_root)) {
		struct file dir, tail_file;
		struct collect_state mid = { .ctx = { .actor = collect_actor }, .stop_at = 2 };

		check(!vfs_open_path(&priv_root, &priv_root, "/d", O_RDONLY | O_DIRECTORY, &dir) &&
		      !vfs_iterate(&dir, &mid.ctx) && mid.count == 2 && mid.ctx.pos == 2 &&
		      !vfs_open_path(&priv_root, &priv_root, "/d/tail",
				     O_CREAT | O_EXCL | O_RDWR, &tail_file) &&
		      !(mid.stop_at = 8, vfs_iterate(&dir, &mid.ctx)) &&
		      mid.count == 5 &&
		      !strcmp(mid.entries[2].name, "f") &&
		      !strcmp(mid.entries[3].name, "new") &&
		      !strcmp(mid.entries[4].name, "tail"),
		      "ramfs: tail insertion keeps cursor stable when creating files mid-iteration");
		vfs_umount_tree(priv_root.mnt);
	}
}

void test_initramfs(void)
{
	u8 archive[512];
	struct inode *root;
	struct file file;
	char buf[3];
	u64 before = buddy_free_pages();
	size_t dir = member(archive, "d", 0040755, "");
	size_t members = dir + member(archive + dir, "d/f", 0100644, "abc");
	size_t total = members + member(archive + members, "TRAILER!!!", 0, "");
	int err = ramfs_mount(archive, total, &root);

	check(!err, "newc: mount a directory and a padded regular file");
	if (!err) {
		check(!vfs_open(root, "/d/f", &file) && vfs_read_at(&file, 0, buf, 3) == 3 &&
		      !memcmp(buf, "abc", 3), "newc: read nested member data");
		test_writable_tree(root);
		check(!memcmp(archive + members - 4, "abc", 3), "ramfs: archive bytes stay immutable");
		ramfs_destroy(root);
	}
	check(buddy_free_pages() == before, "ramfs: release the whole tree");

	struct inode *sub_inode = NULL;
	struct path ns_root, mntpt, reg, sub_dir, resolved;
	char ns_name[16];
	if (!ramfs_mount(archive, total, &root) && !ramfs_mount(archive, total, &sub_inode)) {
		err = vfs_mount_root(root, ramfs_destroy, &ns_root);
		check(!err, "vfs: create private root mount");
		if (!err) {
			check(!path_walk(&ns_root, &ns_root, "/d/f", 0, &reg) &&
			      vfs_mount(&reg, sub_inode, ramfs_destroy) == -ENOTDIR &&
			      !path_walk(&ns_root, &ns_root, "/d", 0, &mntpt) &&
			      !vfs_mount(&mntpt, sub_inode, ramfs_destroy) &&
			      vfs_mount(&mntpt, sub_inode, NULL) == -EEXIST &&
			      !path_walk(&ns_root, &ns_root, "d/d", 0, &sub_dir) &&
			      !path_walk(&sub_dir, &ns_root, "f", 0, &resolved) &&
			      vfs_path_name(&resolved, &ns_root, ns_name, sizeof(ns_name)) == 6 &&
			      !strcmp(ns_name, "/d/d/f") &&
			      path_walk(&resolved, &ns_root, "..", 0, &resolved) == -ENOTDIR &&
			      !path_walk(&sub_dir, &ns_root, "..", 0, &resolved) &&
			      resolved.mnt != ns_root.mnt &&
			      resolved.dentry == resolved.mnt->root &&
			      vfs_path_name(&resolved, &ns_root, ns_name, sizeof(ns_name)) == 2 &&
			      !strcmp(ns_name, "/d") &&
			      !path_walk(&resolved, &ns_root, "..", 0, &resolved) &&
			      resolved.mnt == ns_root.mnt && resolved.dentry == ns_root.dentry,
			      "vfs: nested mount validation, traversal and ..");
			vfs_umount_tree(ns_root.mnt);
		} else {
			ramfs_destroy(root);
			ramfs_destroy(sub_inode);
		}
	}
	check(buddy_free_pages() == before, "vfs: umount tree reclaims dentries, mounts and filesystems");

	expect_rejected(archive, 5, -EINVAL, "newc: truncated header");
	expect_rejected(archive, dir + 111, -EINVAL, "newc: truncated name");
	expect_rejected(archive, members - 2, -EINVAL, "newc: truncated data");
	expect_rejected(archive, members - 1, -EINVAL, "newc: truncated alignment");
	expect_rejected(archive, members, -EINVAL, "newc: missing trailer rolls back prior members");
	archive[total] = 1;
	expect_rejected(archive, total + 1, -EINVAL, "newc: trailing garbage");
	archive[dir + 110 + 3] = 'x';
	expect_rejected(archive, total, -EINVAL, "newc: unterminated member name");
	archive[dir + 110 + 3] = 0;
	archive[dir + 54] = 'G';
	expect_rejected(archive, total, -EINVAL, "newc: malformed hexadecimal size field");
	archive[dir + 54] = '0';
	archive[0] = '1';
	expect_rejected(archive, total, -EINVAL, "newc: invalid magic");

	static const struct {
		const char *name;
		unsigned int mode;
		int error;
	} invalid[] = {
		{ "d", 0040755, -EEXIST }, { "d/../file", 0100644, -EINVAL },
		{ "/file", 0100644, -EINVAL }, { "d/f/sub", 0100644, -ENOTDIR },
		{ "absent/f", 0100644, -ENOENT }, { "link", 0120777, -EINVAL },
	};
	archive[0] = '0';
	for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
		size_t end = members + member(archive + members, invalid[i].name, invalid[i].mode, "");
		end += member(archive + end, "TRAILER!!!", 0, "");
		expect_rejected(archive, end, invalid[i].error, invalid[i].name);
	}
}
