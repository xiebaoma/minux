#include <minux/buddy.h>
#include <minux/console.h>
#include <minux/errno.h>
#include <minux/fcntl.h>
#include <minux/irq.h>
#include <minux/mm.h>
#include <minux/page.h>
#include <minux/poll.h>
#include <minux/ramfs.h>
#include <minux/selftest.h>
#include <minux/signal.h>
#include <minux/slab.h>
#include <minux/sprintf.h>
#include <minux/string.h>
#include <minux/task.h>
#include <minux/timer.h>
#include <minux/tty.h>
#include <minux/virtio_net.h>
#include <minux/wait.h>
#include "test.h"
#include "user_wait_probe.h"

#define WAIT_PROBE_CODE      0x10000UL

extern const char wait_probe_start[], wait_probe_end[];
extern const char wait_probe_parent_first[], wait_probe_child_first[];
extern const char wait_probe_parent_fault[], wait_probe_parent_orphans[];
extern const char wait_probe_child[], wait_probe_fault[], wait_probe_fork[], wait_probe_fork_oom[];

extern const char wait_probe_exec[], wait_probe_exec_errors[], wait_probe_files[], wait_probe_pipes[];
extern const char wait_probe_commands[];
extern const char wait_probe_tty[];
extern const char wait_probe_mmap[];
extern const char wait_probe_cwd[];
extern const char wait_probe_getdents[];
extern const char wait_probe_dirs[];
extern const char wait_probe_signals[];
extern const char wait_probe_libc[];
extern const char wait_probe_tools[];
extern const char wait_probe_time[];
extern const char wait_probe_rusage[];
extern const char wait_probe_poll[];
extern const char wait_probe_proc[];
extern const char wait_probe_udp[];
extern const char wait_probe_icmp[];
extern const char wait_probe_udp_network[];
extern const char wait_probe_pgrp[];
extern const char wait_probe_signal[];

_Static_assert(WAIT_PROBE_PAGE_BYTES == PAGE_SIZE, "wait probe page size mismatch");

static struct {
	unsigned int blocked_parents;
	unsigned int runnable_parents;
	unsigned int orphans;
	bool parent_done;
} observed;

static struct task_struct *create_wait_probe(const char *entry)
{
	const size_t code_size = (uintptr_t)wait_probe_end - (uintptr_t)wait_probe_start;
	const uintptr_t code_end = WAIT_PROBE_CODE + pfn_up(code_size) * PAGE_SIZE;
	const uintptr_t stack_top = code_end + PAGE_SIZE;
	const uintptr_t pc = WAIT_PROBE_CODE + ((uintptr_t)entry - (uintptr_t)wait_probe_start);
	struct mm_struct *mm = mm_alloc();
	struct task_struct *task;

	if (!mm)
		return NULL;
	if (!code_size ||
	    !mm_add_vma(mm, WAIT_PROBE_CODE, code_end, VM_READ | VM_EXEC) ||
	    !mm_add_vma(mm, code_end, stack_top, VM_READ | VM_WRITE))
		goto fail;
	for (size_t off = 0; off < code_size; off += PAGE_SIZE) {
		struct page *code = mm_populate_page(mm, WAIT_PROBE_CODE + off);
		size_t chunk = code_size - off < PAGE_SIZE ? code_size - off : PAGE_SIZE;

		if (!code)
			goto fail;
		memcpy(page_address(code), wait_probe_start + off, chunk);
	}
	if (!mm_populate_page(mm, code_end))
		goto fail;
	task = task_create_user(mm, pc, stack_top);
	if (task)
		return task;
fail:
	mm_destroy(mm);
	return NULL;
}

static long spawn_child(const char *entry, bool run_first)
{
	struct task_struct *child = create_wait_probe(entry);
	int pid;

	if (!child)
		return -1;
	pid = child->pid;
	if (run_first) {
		u64 free_before_exit = buddy_free_pages();

		/* 启动自测尚未开定时器，主动切换保证这个子进程先退出。 */
		schedule();
		check(child->state == TASK_ZOMBIE && !child->stack_page &&
		      !child->mm && !child->context &&
		      buddy_free_pages() >= free_before_exit + (1UL << TASK_STACK_ORDER),
		      "wait4: exited child releases execution resources before it is reaped");
	}
	return pid;
}

/* 此时硬件 IRQ 尚未开启，用手动取数的发送端稳定复现队列满。 */
static bool tx_irq;
static u8 flushed[4];
static size_t flushed_count;

static void capture_byte(u8 byte)
{
	if (flushed_count < sizeof(flushed))
		flushed[flushed_count] = byte;
	flushed_count++;
}

static void set_tx_irq(bool enabled)
{
	tx_irq = enabled;
}

static void interrupt_writer(void *arg)
{
	struct task_struct *writer = arg;

	check(writer->state == TASK_INTERRUPTIBLE, "tty: full queue puts the writer to sleep");
	signal_send_pid(writer->pid, SIGINT);
}

static void drain_fifo(void *arg)
{
	struct task_struct *writer = arg;
	unsigned long irq = arch_local_irq_save();
	u8 buf[16];

	check(writer->state == TASK_INTERRUPTIBLE, "tty: writer waits for TX space");
	tty_tx_pull(buf, sizeof(buf));
	arch_local_irq_restore(irq);
}

static void test_tty_tx(void)
{
	const struct stream_operations *ops = console_get_operations();
	struct file file = { .access = O_WRONLY, .flags = O_NONBLOCK };
	struct task_struct *self = task_current();
	u8 buf[16];

	tty_bind_output(set_tx_irq, capture_byte);
	/* 探针的代码页是已映射的可读用户缓冲区。 */
	ssize_t n = ops->write(&file, WAIT_PROBE_CODE, PAGE_SIZE);
	check(n > 0 && (size_t)n < PAGE_SIZE && tx_irq, "tty: short nonblocking write starts TX");
	check(!(ops->poll(&file, NULL) & POLLOUT) &&
	      ops->write(&file, WAIT_PROBE_CODE, 1) == -EAGAIN,
	      "tty: full queue clears POLLOUT and returns EAGAIN");
	file.flags = 0;
	/* 分别打断没有进展的写和已有部分进展的写。 */
	for (int progress = 0; progress <= 1; progress++) {
		if (progress)
			tty_tx_pull(buf, sizeof(buf));
		u64 saved = self->sig_pending;
		struct task_struct *sender = task_create(interrupt_writer, self);
		check(sender != NULL, "tty: create a signal sender");
		if (!sender)
			break;
		ssize_t written = ops->write(&file, WAIT_PROBE_CODE, PAGE_SIZE);
		check(progress ? written > 0 && written <= (ssize_t)sizeof(buf) : written == -EINTR,
		      "tty: SIGINT preserves partial progress or returns EINTR");
		self->sig_pending = saved;
	}
	check(task_create(drain_fifo, self) && ops->write(&file, WAIT_PROBE_CODE, 1) == 1,
	      "tty: TX interrupt wakes a blocked writer");
	check(ops->poll(&file, NULL) & POLLOUT, "tty: draining a FIFO restores POLLOUT");
	while (tty_tx_pull(buf, sizeof(buf)))
		;
	check(!tx_irq, "tty: empty queue disables TX");
	tty_echo("\n", 1);
	check(tx_irq && tty_tx_pull(buf, 1) == 1 && buf[0] == '\r' && tx_irq &&
	      tty_tx_pull(buf, 1) == 1 && buf[0] == '\n' && !tx_irq,
	      "tty: echo restarts TX and CRLF can span interrupts");
	flushed_count = 0;
	tty_echo("123456789abcdef\nX\n", 18);
	check(tty_tx_pull(buf, sizeof(buf)) == 16 && buf[15] == '\r',
	      "tty: first FIFO ends with CR");
	tty_flush_output();
	check(!tx_irq && flushed_count == 4 && !memcmp(flushed, "\nX\r\n", 4),
	      "tty: shutdown completes a split CRLF exactly once");
	tty_bind_output(NULL, NULL);
}

long selftest_user_wait(unsigned long action)
{
	struct task_struct *parent = task_current()->parent;

	switch (action) {
	case WAIT_PROBE_SPAWN:
		return spawn_child(wait_probe_child, false);
	case WAIT_PROBE_SPAWN_EXITED:
		return spawn_child(wait_probe_child, true);
	case WAIT_PROBE_SPAWN_FAULT:
		return spawn_child(wait_probe_fault, false);
	case WAIT_PROBE_CHILD_STARTED:
		if (!parent)
			observed.orphans++;
		else if (parent->state == TASK_BLOCKED || parent->state == TASK_INTERRUPTIBLE)
			observed.blocked_parents++;
		else if (parent->state == TASK_RUNNABLE)
			observed.runnable_parents++;
		return 0;
	case WAIT_PROBE_PARENT_DONE:
		observed.parent_done = true;
		return 0;
	case WAIT_PROBE_TTY_INTR: {
		const char seq[] = "ab\003OK\n";

		for (size_t i = 0; i < sizeof(seq) - 1; i++)
			tty_receive_char((u8)seq[i]);
		return 0;
	}
	case WAIT_PROBE_TTY_NEWLINE:
		tty_receive_char('\n');
		return 0;
	case WAIT_PROBE_TTY_TX:
		test_tty_tx();
		return 0;
	default:
		return -1;
	}
}

static void test_fork_oom(void)
{
	u64 baseline = buddy_free_pages();
	struct task_struct *parent = create_wait_probe(wait_probe_fork_oom);
	struct page *stack = alloc_pages(TASK_STACK_ORDER);
	struct test_held_page *held;

	check(parent && stack, "fork: prepare a parent and reserve one child kernel stack");
	if (parent && stack) {
		held = test_hold_all_but(0);
		free_pages(stack, TASK_STACK_ORDER);
		observed.parent_done = false;
		task_idle_once();
		check(observed.parent_done, "fork/execve: failed allocations preserve the caller, its stack and its children");
		test_release_held(held);
	} else {
		if (parent)
			task_destroy(parent);
		if (stack)
			free_pages(stack, TASK_STACK_ORDER);
	}
	check(buddy_free_pages() == baseline, "fork: failed syscall releases the provisional task and stack");
}

static int fail_truncate(struct inode *inode)
{
	(void)inode;
	return -EIO;
}

static void test_runtime_user_probe(const char *entry, const char *path, const char *description,
				    void (*after_exit)(void))
{
	struct inode *inode;
	int err = vfs_lookup(root_inode, path, &inode);

	/* 将正常保留的 VFS 目录项纳入资源基线。 */
	check(!err, "runtime probe: locate the user ABI program");
	if (err)
		return;
	u64 free_before = buddy_free_pages();
	size_t slab_before = slab_allocated_objects();
	observed.parent_done = false;
	struct task_struct *probe = create_wait_probe(entry);

	check(probe != NULL, "runtime probe: create the user ABI probe");
	if (probe) {
		while (task_has_user_tasks())
			task_idle_once();
		check(observed.parent_done, description);
		if (after_exit)
			after_exit();
		check(buddy_free_pages() == free_before && slab_allocated_objects() == slab_before,
		      "runtime probe: reclaim tasks, files, and allocations after exit");
	}
}

void test_user_time(void)
{
	test_runtime_user_probe(wait_probe_time, "/test/time",
				"time: libc clock, sleep, errno, signal exit and parent reaping", NULL);
}

void test_user_rusage(void)
{
	test_runtime_user_probe(wait_probe_rusage, "/test/rusage",
				"rusage: self/thread/children minor faults, COW, execve, switches and CPU time",
				NULL);
}

void test_user_poll(void)
{
	test_runtime_user_probe(wait_probe_poll, "/test/poll",
				"ppoll: multiple fds, pipe events, timeout, faults and temporary signal mask", NULL);
}

struct kproc_probe {
	struct wait_queue gate;
	bool release;
	bool done;
};

static bool kproc_should_exit(void *arg)
{
	return ((struct kproc_probe *)arg)->release;
}

static void kproc_worker(void *arg)
{
	struct kproc_probe *probe = arg;

	wait_event(&probe->gate, kproc_should_exit, probe);
	probe->done = true;
}

void test_user_proc(void)
{
	struct inode *inode;
	bool ready = !vfs_lookup(root_inode, "/proc/meminfo", &inode) &&
		     !vfs_lookup(root_inode, "/proc/uptime", &inode) &&
		     !vfs_lookup(root_inode, "/proc/0/stat", &inode) &&
		     !vfs_lookup(root_inode, "/proc/0/maps", &inode) &&
		     !vfs_lookup(root_inode, "/test/proc", &inode);

	check(ready, "procfs: locate permanent memory, uptime and idle task files");
	if (!ready)
		return;

	u64 base_pages = buddy_free_pages();
	size_t base_slab = slab_allocated_objects();
	struct kproc_probe kprobe = { 0 };
	char kdir[24], kstat[32];

	init_wait_queue(&kprobe.gate);
	struct task_struct *kt = task_create_named("kworker", kproc_worker, &kprobe);
	check(kt && kt->pid > 0 && kt->pgid == 0, "procfs: assign positive PID and zero PGID to kernel thread");
	if (!kt)
		return;
	int kpid = kt->pid;
	while (kt->state != TASK_BLOCKED)
		task_idle_once();
	snprintf(kdir, sizeof(kdir), "/proc/%d", kpid);
	snprintf(kstat, sizeof(kstat), "/proc/%d/stat", kpid);
	check(!vfs_lookup(root_inode, kstat, &inode), "procfs: expose blocked kernel thread stat");

	test_runtime_user_probe(wait_probe_proc, "/test/proc",
				"procfs: directory, read-only snapshots, memory, uptime and kernel/user PID lifecycle", NULL);

	kprobe.release = true;
	wake_up_all(&kprobe.gate);
	while (!kprobe.done || task_get_info(kpid, NULL))
		task_idle_once();
	check(kprobe.done &&
	      vfs_lookup(root_inode, kdir, &inode) == -ENOENT &&
	      vfs_lookup(root_inode, kstat, &inode) == -ENOENT &&
	      buddy_free_pages() == base_pages &&
	      slab_allocated_objects() == base_slab,
	      "procfs: invalidate exited kernel thread dentries and reclaim all resources");
}

void test_user_udp(void)
{
	test_runtime_user_probe(wait_probe_udp, "/test/udp",
				"UDP: libc ABI, datagrams, socket readiness, interruption and port lifetime", NULL);
}

void test_user_icmp(void)
{
	test_runtime_user_probe(wait_probe_icmp, "/test/icmp",
				"ICMP: Echo-only datagrams, identifier isolation, readiness and fd lifetime", NULL);
}

static void check_network_drained(void)
{
	u64 deadline = monotonic_time_ns() + NSEC_PER_SEC;

	while ((!selftest_net_queues_empty() || !virtio_net_tx_idle()) && monotonic_time_ns() < deadline)
		task_idle_once();
	check(selftest_net_queues_empty(), "UDP: receive and ARP queues are empty after socket close");
	check(virtio_net_tx_idle(), "UDP: virtio TX descriptors reclaimed after the final datagram");
}

void test_user_udp_network(void)
{
	struct inode *console;
	int err = vfs_lookup(root_inode, "/dev/console", &console);

	/* 探针用串口告知宿主机何时端口已绑定，把目录项纳入内存基线。 */
	check(!err, "UDP: locate the console for the host handshake");
	if (!err)
		test_runtime_user_probe(wait_probe_udp_network, "/test/udp-network",
					"UDP: compare short and MTU datagrams in both directions", check_network_drained);
}

void test_user_wait(void)
{
	static const struct {
		const char *entry;
		unsigned int blocked_parents;
		unsigned int runnable_parents;
		unsigned int orphans;
		const char *description;
	} cases[] = {
		{ wait_probe_exec, 0, 0, 0,
		  "execve: replace a forked process, preserve its PID and reap the whole family" },
		{ wait_probe_pipes, 0, 0, 0,
		  "pipe: blocking and nonblocking I/O, atomic small writes, short writes, peer close and EOF" },
		{ wait_probe_commands, 0, 0, 0,
		  "commands: echo arguments, cat binary data, exit status and a shell pipeline larger than PIPE_BUF" },
		{ wait_probe_tty, 0, 0, 0,
		  "tty: retain data on EFAULT, consume EOF and report EAGAIN before a line is committed" },
		{ wait_probe_files, 0, 0, 0,
		  "fd: access modes, short I/O, EFAULT, truncate errors, EMFILE, slot reuse and exit cleanup" },
		{ wait_probe_exec_errors, 0, 0, 0,
		  "execve: invalid ELF, pathname and vectors return to the same user program" },
		{ wait_probe_fork, 0, 0, 0,
		  "fork: repeated user clone, store, kernel copy and wait preserve private stacks and PIDs" },
		{ wait_probe_mmap, 0, 0, 0,
		  "mmap: raw/libc errno, COW across fork, VMA split SIGSEGV, heap churn and page reclaim" },
		{ wait_probe_cwd, 0, 0, 0,
		  "cwd: chdir, fchdir, getcwd, dirfd openat, fork cwd isolation and relative execve" },
		{ wait_probe_getdents, 0, 0, 0,
		  "getdents64: batched reads, EINVAL/ENOTDIR/EFAULT, shared fork cursor and mountpoint DT_DIR" },
		{ wait_probe_dirs, 0, 0, 0,
		  "dirs: libc paths, batched getdents64, file create and truncate, and shell redirection" },
		{ wait_probe_signals, 0, 0, 0,
		  "signals: libc pgrp/exec inheritance, group SIGINT paths, tty handoff and script kill" },
		{ wait_probe_libc, 0, 0, 0,
		  "libc: buffered stdio, shared file status flags, formatting and POSIX regex" },
		{ wait_probe_tools, 0, 0, 0,
		  "tools: native mkdir, cp, mv, rm, head, tail, grep, tee and shell pipelines" },
		{ wait_probe_pgrp, 0, 0, 0,
		  "pgrp: setpgid/getpgid errors, fork inheritance, execve EACCES and group wait4" },
		{ wait_probe_signal, 0, 0, 0,
		  "signal: rt_sigaction/rt_sigprocmask/kill ABI, SIG_IGN discard and delivery" },
		{ wait_probe_parent_first, 1, 0, 0,
		  "wait4: parent blocks before child exits and wakes with its PID and status" },
		{ wait_probe_child_first, 0, 3, 0,
		  "wait4: reap already exited children and handle a bad status address" },
		{ wait_probe_parent_fault, 0, 0, 0,
		  "wait4: parent observes its child's exceptional exit status" },
		{ wait_probe_parent_orphans, 0, 1, 1,
		  "exit: release zombie children and let live orphans exit independently" },
	};
	unsigned long flags = arch_local_irq_save();
	struct task_struct *boot = task_current();
	u64 free_before = buddy_free_pages();

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		struct task_struct *parent;
		struct path saved_root = vfs_root;
		size_t slab_before_case = slab_allocated_objects();
		bool private_fs = false;

		/* 写文件的探针使用独立挂载，卸载后仍可精确核对页数与 slab 对象数。 */
		if (cases[i].entry == wait_probe_exec || cases[i].entry == wait_probe_files ||
		    cases[i].entry == wait_probe_commands || cases[i].entry == wait_probe_mmap ||
		    cases[i].entry == wait_probe_cwd || cases[i].entry == wait_probe_getdents ||
		    cases[i].entry == wait_probe_dirs || cases[i].entry == wait_probe_signals ||
		    cases[i].entry == wait_probe_libc || cases[i].entry == wait_probe_tools) {
			int err = rootfs_init();
			check(!err, "mount a private filesystem for the user file probe");
			if (err)
				continue;
			private_fs = true;
			err = test_mount_fixture();
			check(!err, "mount the private cross-mount fixture");
			if (err) {
				struct vfsmount *mnt = vfs_root.mnt;

				vfs_set_root(&saved_root);
				vfs_umount_tree(mnt);
				continue;
			}
			if (cases[i].entry == wait_probe_files) {
				struct inode *inode;

				err = vfs_lookup(root_inode, "/test/truncated", &inode);
				check(!err, "fd: locate the private inode for truncate error injection");
				if (!err)
					inode->truncate = fail_truncate;
			}
		}
		memset(&observed, 0, sizeof(observed));
		parent = create_wait_probe(cases[i].entry);
		check(parent != NULL, "wait4: create the user parent probe");
		if (parent) {
			if (cases[i].entry == wait_probe_tty) {
				const char input[] = "abc\004\b\n\004Z\nu";
				for (size_t j = 0; j < sizeof(input) - 1; j++)
					tty_receive_char(input[j]);
			}
			task_idle_once();
			/* 每一轮 wait4 都可能由 idle 回收子进程后才唤醒父进程。 */
			for (unsigned int n = 0; n < 32; n++) {
				schedule();
				if (observed.parent_done)
					break;
			}
		}
		check(observed.parent_done &&
		      observed.blocked_parents == cases[i].blocked_parents &&
		      observed.runnable_parents == cases[i].runnable_parents &&
		      observed.orphans == cases[i].orphans,
		      cases[i].description);
		if (vfs_root.mnt != saved_root.mnt) {
			struct vfsmount *private_mnt = vfs_root.mnt;

			vfs_set_root(&saved_root);
			vfs_umount_tree(private_mnt);
		}
		tty_set_fg_pgrp(0);
		check(task_current() == boot && buddy_free_pages() == free_before &&
		      (!private_fs || slab_allocated_objects() == slab_before_case),
		      "wait4: all process records, address spaces, dentries and inodes are reclaimed");
	}
	test_fork_oom();
	arch_local_irq_restore(flags);
}
