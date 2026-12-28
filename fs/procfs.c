#include <minux/buddy.h>
#include <minux/container_of.h>
#include <minux/errno.h>
#include <minux/fs.h>
#include <minux/irq.h>
#include <minux/limits.h>
#include <minux/mm.h>
#include <minux/page.h>
#include <minux/procfs.h>
#include <minux/slab.h>
#include <minux/sprintf.h>
#include <minux/string.h>
#include <minux/task.h>
#include <minux/timer.h>

#define PROC_ROOT_INO 1
#define PROC_MEMINFO_INO 2
#define PROC_UPTIME_INO 3
#define PID_COOKIE_BASE 4UL
#define PID_NAME_SIZE 11

struct procfs {
	struct inode root, meminfo, uptime;
	struct path mountpoint;
	struct list_head list;
};

struct proc_pid_inode {
	struct inode inode;
	int pid;
};

/* rootfs 自测可同时保有多个挂载，进程回收时使所有缓存失效。 */
static struct list_head proc_mounts;

static u64 pid_ino(int pid)
{
	return PROC_UPTIME_INO + 1 + 3 * (u64)pid;
}

static int parse_pid(const char *name, size_t len)
{
	int pid = 0;

	if (!len)
		return -1;
	if (len == 1 && name[0] == '0')
		return 0;
	if (name[0] == '0')
		return -1;
	for (size_t i = 0; i < len; i++) {
		int digit = name[i] - '0';

		if (digit < 0 || digit > 9 || pid > (INT_MAX - digit) / 10)
			return -1;
		pid = pid * 10 + digit;
	}
	return pid;
}

static bool pid_revalidate(const struct inode *inode)
{
	const struct proc_pid_inode *node = container_of(inode, struct proc_pid_inode, inode);

	return task_get_info(node->pid, NULL);
}

static void pid_evict(struct inode *inode)
{
	kfree(container_of(inode, struct proc_pid_inode, inode));
}

static char proc_state(enum task_state state)
{
	switch (state) {
	case TASK_INTERRUPTIBLE:
		return 'S';
	case TASK_BLOCKED:
		return 'D';
	case TASK_ZOMBIE:
		return 'Z';
	default:
		return 'R';
	}
}

static int proc_snapshot(const struct inode *inode, struct file_snapshot **out)
{
	struct file_snapshot *snapshot;
	char text[128];
	int len;

	if (inode->ino == PROC_MEMINFO_INO) {
		u64 total = buddy_managed_pages() * (PAGE_SIZE / 1024);
		u64 free = buddy_free_pages() * (PAGE_SIZE / 1024);

		len = snprintf(text, sizeof(text), "MemTotal: %llu kB\nMemFree: %llu kB\n",
			       total, free);
	} else if (inode->ino == PROC_UPTIME_INO) {
		u64 ns = monotonic_time_ns();

		len = snprintf(text, sizeof(text), "%llu.%02llu\n", ns / NSEC_PER_SEC,
			       ns % NSEC_PER_SEC / (NSEC_PER_SEC / 100));
	} else {
		const struct proc_pid_inode *node = container_of(inode, struct proc_pid_inode, inode);
		struct task_info info;

		if (!task_get_info(node->pid, &info))
			return -ENOENT;
		len = snprintf(text, sizeof(text), "%d (%s) %c %d %d\n", node->pid, info.comm,
			       proc_state(info.state), info.ppid, info.pgid);
	}
	if (len < 0 || (size_t)len >= sizeof(text))
		return -EOVERFLOW;
	snapshot = kmalloc(sizeof(*snapshot) + len);
	if (!snapshot)
		return -ENOMEM;
	snapshot->size = len;
	memcpy(snapshot->data, text, len);
	*out = snapshot;
	return 0;
}

static bool proc_emit(struct dir_context *ctx, const char *name, size_t next_pos,
		      u64 ino, unsigned char type)
{
	if (!ctx->actor(ctx, name, strlen(name), next_pos, ino, type))
		return false;
	ctx->pos = next_pos;
	return true;
}

#define PROC_MAPS_LINE_MAX 56

struct maps_writer {
	char *data;
	size_t cap;
	size_t len;
	bool overflow;
};

static bool count_vma(uintptr_t start, uintptr_t end, unsigned int flags, void *arg)
{
	(void)start;
	(void)end;
	(void)flags;
	(*(size_t *)arg)++;
	return true;
}

static bool format_vma(uintptr_t start, uintptr_t end, unsigned int flags, void *arg)
{
	struct maps_writer *w = arg;
	int n = snprintf(w->data + w->len, w->cap + 1 - w->len,
			 "%08lx-%08lx %c%c%cp 00000000 00:00 0\n",
			 (unsigned long)start, (unsigned long)end,
			 (flags & VM_READ) ? 'r' : '-',
			 (flags & VM_WRITE) ? 'w' : '-',
			 (flags & VM_EXEC) ? 'x' : '-');

	if (n < 0 || (size_t)n > w->cap - w->len) {
		w->overflow = true;
		return false;
	}
	w->len += (size_t)n;
	return true;
}

static int proc_maps_snapshot(const struct inode *inode, struct file_snapshot **out)
{
	const struct proc_pid_inode *node = container_of(inode, struct proc_pid_inode, inode);

	for (;;) {
		size_t count = 0;

		if (!task_for_each_vma(node->pid, count_vma, &count))
			return -ENOENT;
		if (count > (SIZE_MAX - sizeof(struct file_snapshot) - 1) / PROC_MAPS_LINE_MAX)
			return -EOVERFLOW;
		size_t cap = count * PROC_MAPS_LINE_MAX;
		struct file_snapshot *snapshot = kmalloc(sizeof(*snapshot) + cap + 1);

		if (!snapshot)
			return -ENOMEM;
		struct maps_writer writer = { .data = snapshot->data, .cap = cap };

		if (!task_for_each_vma(node->pid, format_vma, &writer)) {
			kfree(snapshot);
			return -ENOENT;
		}
		if (writer.overflow) {
			kfree(snapshot);
			continue;
		}
		snapshot->size = writer.len;
		*out = snapshot;
		return 0;
	}
}

static int proc_pid_iterate(const struct inode *dir, struct dir_context *ctx)
{
	if (!pid_revalidate(dir))
		return -ENOENT;
	if (ctx->pos == 0 && !proc_emit(ctx, ".", 1, dir->ino, DT_DIR))
		return 0;
	if (ctx->pos == 1 && !proc_emit(ctx, "..", 2, PROC_ROOT_INO, DT_DIR))
		return 0;
	if (ctx->pos == 2 && !proc_emit(ctx, "stat", 3, dir->ino + 1, DT_REG))
		return 0;
	if (ctx->pos == 3)
		proc_emit(ctx, "maps", 4, dir->ino + 2, DT_REG);
	return 0;
}

static int proc_pid_lookup(const struct inode *dir, const char *name, size_t len, struct inode **out)
{
	const struct proc_pid_inode *parent = container_of(dir, struct proc_pid_inode, inode);
	struct proc_pid_inode *node;
	int (*snapshot)(const struct inode *, struct file_snapshot **);
	u64 ino;

	if (len == sizeof("stat") - 1 && !memcmp(name, "stat", len)) {
		ino = dir->ino + 1;
		snapshot = proc_snapshot;
	} else if (len == sizeof("maps") - 1 && !memcmp(name, "maps", len)) {
		ino = dir->ino + 2;
		snapshot = proc_maps_snapshot;
	} else {
		return -ENOENT;
	}
	node = kzalloc(sizeof(*node));
	if (!node)
		return -ENOMEM;
	node->pid = parent->pid;
	node->inode = (struct inode){
		.ino = ino, .mode = S_IFREG | 0444, .nlink = 1,
		.snapshot = snapshot, .revalidate = pid_revalidate, .evict = pid_evict,
	};
	*out = &node->inode;
	return 0;
}

static int proc_root_lookup(const struct inode *dir, const char *name, size_t len,
			    struct inode **out)
{
	struct procfs *fs = container_of(dir, struct procfs, root);
	struct proc_pid_inode *node;
	int pid;

	if (len == sizeof("meminfo") - 1 && !memcmp(name, "meminfo", len)) {
		*out = &fs->meminfo;
		return 0;
	}
	if (len == sizeof("uptime") - 1 && !memcmp(name, "uptime", len)) {
		*out = &fs->uptime;
		return 0;
	}
	pid = parse_pid(name, len);
	if (pid < 0 || !task_get_info(pid, NULL))
		return -ENOENT;
	node = kzalloc(sizeof(*node));
	if (!node)
		return -ENOMEM;
	node->pid = pid;
	node->inode = (struct inode){
		.ino = pid_ino(pid), .mode = S_IFDIR | 0555, .nlink = 2,
		.lookup = proc_pid_lookup, .iterate = proc_pid_iterate,
		.revalidate = pid_revalidate, .evict = pid_evict,
	};
	*out = &node->inode;
	return 0;
}

static bool proc_emit_pid(int pid, void *arg)
{
	struct dir_context *ctx = arg;
	char name[PID_NAME_SIZE];

	snprintf(name, sizeof(name), "%d", pid);
	return proc_emit(ctx, name, (size_t)pid + PID_COOKIE_BASE + 1, pid_ino(pid), DT_DIR);
}

static int proc_root_iterate(const struct inode *dir, struct dir_context *ctx)
{
	if (ctx->pos == 0 && !proc_emit(ctx, ".", 1, dir->ino, DT_DIR))
		return 0;
	if (ctx->pos == 1 && !proc_emit(ctx, "..", 2, dir->ino, DT_DIR))
		return 0;
	if (ctx->pos == 2 && !proc_emit(ctx, "meminfo", 3, PROC_MEMINFO_INO, DT_REG))
		return 0;
	if (ctx->pos == 3 && !proc_emit(ctx, "uptime", 4, PROC_UPTIME_INO, DT_REG))
		return 0;
	if (ctx->pos <= PID_COOKIE_BASE + INT_MAX)
		task_for_each_pid((int)(ctx->pos - PID_COOKIE_BASE), proc_emit_pid, ctx);
	return 0;
}

static void procfs_destroy(struct inode *root)
{
	struct procfs *fs = container_of(root, struct procfs, root);

	list_del(&fs->list);
	kfree(fs);
}

int procfs_mount(const struct path *root)
{
	struct path mountpoint;
	struct procfs *fs;
	unsigned long irq;
	int err = path_walk(root, root, "/proc", 0, &mountpoint);

	if (err)
		return err;
	fs = kzalloc(sizeof(*fs));
	if (!fs)
		return -ENOMEM;
	fs->mountpoint = mountpoint;
	fs->root = (struct inode){
		.ino = PROC_ROOT_INO, .mode = S_IFDIR | 0555, .nlink = 2,
		.lookup = proc_root_lookup, .iterate = proc_root_iterate,
	};
	fs->meminfo = (struct inode){
		.ino = PROC_MEMINFO_INO, .mode = S_IFREG | 0444, .nlink = 1, .snapshot = proc_snapshot,
	};
	fs->uptime = (struct inode){
		.ino = PROC_UPTIME_INO, .mode = S_IFREG | 0444, .nlink = 1, .snapshot = proc_snapshot,
	};
	irq = arch_local_irq_save();
	if (!proc_mounts.next)
		INIT_LIST_HEAD(&proc_mounts);
	err = vfs_mount(&mountpoint, &fs->root, procfs_destroy);
	if (err)
		kfree(fs);
	else
		list_add_tail(&fs->list, &proc_mounts);
	arch_local_irq_restore(irq);
	return err;
}

void procfs_forget_pid(int pid)
{
	unsigned long irq = arch_local_irq_save();
	struct procfs *fs;
	char name[PID_NAME_SIZE];
	size_t len = snprintf(name, sizeof(name), "%d", pid);

	if (proc_mounts.next) {
		list_for_each_entry(fs, &proc_mounts, list)
			vfs_invalidate_child(&fs->mountpoint, name, len);
	}
	arch_local_irq_restore(irq);
}
