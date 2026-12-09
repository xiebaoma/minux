/*
 * 先运行启动自测，打开设备中断后运行抢占自测并汇总。
 */
#include <asm/selftest.h>
#include <minux/selftest.h>
#include <minux/console.h>
#include <minux/fs.h>
#include <minux/printk.h>
#include <minux/reboot.h>
#include <minux/string.h>
#include "test.h"

struct test_suite {
	const char *name;
	void (*run)(void);
};

static const struct test_suite suites[] = {
	{ "string", test_string },
	{ "list",   test_list },
	{ "spinlock", test_spinlock },
	{ "printk", test_printk },
	{ "fdt",    test_fdt },
	{ "memblock", test_memblock },
	{ "buddy",  test_buddy },
	{ "slab",   test_slab },
	{ "sk_buff", test_skbuff },
	{ "loopback", test_loopback },
	ARCH_EARLY_TEST_SUITES
	{ "mm",     test_mm },
	{ "elf",    test_elf },
	{ "initramfs", test_initramfs },
	{ "block (memory)", test_memory_block },
	{ "task",   test_task },
	{ "sched",  test_sched },
};

static int failures;
static int total;
static int all_failures;
static int all_total;
static bool test_net_irq;
static bool test_user_network;
static enum {
	EXT2_PERSIST_NONE,
	EXT2_PERSIST_WRITE,
	EXT2_PERSIST_VERIFY,
	EXT2_PERSIST_SHELL,
} ext2_persistence;

bool selftest_ext2_shell_mode(void)
{
	return ext2_persistence == EXT2_PERSIST_SHELL;
}

void selftest_set_bootargs(const void *value, size_t len)
{
	static const char write[] = "minux.test=ext2-write";
	static const char verify[] = "minux.test=ext2-verify";
	static const char shell[] = "minux.test=ext2-shell";
	static const char net[] = "minux.test=virtio-net";
	static const char network[] = "minux.test=network";

	if (len == sizeof(write) && !memcmp(value, write, len))
		ext2_persistence = EXT2_PERSIST_WRITE;
	else if (len == sizeof(verify) && !memcmp(value, verify, len))
		ext2_persistence = EXT2_PERSIST_VERIFY;
	else if (len == sizeof(shell) && !memcmp(value, shell, len))
		ext2_persistence = EXT2_PERSIST_SHELL;
	else if (len == sizeof(net) && !memcmp(value, net, len))
		test_net_irq = true;
	else if (len == sizeof(network) && !memcmp(value, network, len))
		test_user_network = true;
}

void test_puts(const char *s)
{
	early_console_write(s, strlen(s));
}

static void test_putu(unsigned int n)
{
	char buf[10];
	char *end = buf + sizeof(buf);
	char *p = end;

	do {
		*--p = '0' + n % 10;
		n /= 10;
	} while (n);
	early_console_write(p, end - p);
}

void check(bool ok, const char *what)
{
	total++;
	if (!ok) {
		failures++;
		test_puts("  [FAIL] ");
		test_puts(what);
		test_puts("\n");
	}
}

static void run_suite(const char *name, void (*run)(void))
{
	failures = 0;
	total = 0;

	test_puts("[ RUN      ] ");
	test_puts(name);
	test_puts("\n");
	run();

	test_puts(failures ? "[  FAILED  ] " : "[       OK ] ");
	test_puts(name);
	test_puts(" (");
	test_putu(total - failures);
	test_puts("/");
	test_putu(total);
	test_puts(")\n");

	all_total += total;
	all_failures += failures;
}

void run_selftests(void)
{
	if (ext2_persistence == EXT2_PERSIST_SHELL)
		return;
	test_puts("==== selftest ====\n");
	for (size_t i = 0; i < sizeof(suites) / sizeof(suites[0]); i++)
		run_suite(suites[i].name, suites[i].run);
}

void run_rootfs_selftests(void)
{
	if (ext2_persistence == EXT2_PERSIST_SHELL || test_user_network)
		return;
	if (ext2_persistence != EXT2_PERSIST_NONE) {
		struct vfsmount *mnt = vfs_root.mnt;

		if (ext2_persistence == EXT2_PERSIST_WRITE)
			run_suite("ext2 persistence write", test_ext2_persistence_write);
		else
			run_suite("ext2 persistence verify", test_ext2_persistence_verify);
		vfs_set_root(NULL);
		vfs_umount_tree(mnt);
		machine_power_off();
	}
	run_suite("block (virtio-mmio)", test_virtio_block);
	run_suite("rootfs", test_rootfs);
	run_suite("ext2", test_ext2);
	run_suite("ext2 allocation", test_ext2_alloc);
	run_suite("ext2 direct write", test_ext2_write);
	run_suite("ext2 indirect write", test_ext2_indirect_write);
	run_suite("ext2 create", test_ext2_create);
	run_suite("ext2 truncate", test_ext2_truncate);
	run_suite("ext2 dir ops", test_ext2_dir_ops);
	run_suite("ext2 recovery", test_ext2_recovery);
	run_suite("user wait", test_user_wait);
}

void run_runtime_selftests(void)
{
	if (test_user_network)
		return;
	if (ext2_persistence == EXT2_PERSIST_SHELL) {
		console_loglevel = CONSOLE_LOGLEVEL_ALL;
		return;
	}
	run_suite("preempt", test_preempt);
	run_suite("user preempt", test_user_preempt);
	run_suite("user fault", test_user_fault);
	run_suite("time", test_time);
	run_suite("user time", test_user_time);
	run_suite("poll", test_poll);
	run_suite("user poll", test_user_poll);
	run_suite("procfs", test_user_proc);
	if (test_net_irq)
		run_suite("virtio-net", test_virtio_net);
}

void run_network_selftests(void)
{
	if (ext2_persistence == EXT2_PERSIST_SHELL)
		return;
	run_suite("IPv4 and ICMP", test_ipv4);
	if (test_net_irq)
		run_suite("ARP", test_arp);
	if (test_user_network) {
		run_suite("ICMP gateway", test_icmp_gateway);
		run_suite("UDP user network", test_user_udp_network);
	} else {
		run_suite("UDP interrupt", test_udp_interrupt);
		run_suite("user UDP", test_user_udp);
		run_suite("user ICMP", test_user_icmp);
	}
	test_puts("==== ");
	test_putu(all_total - all_failures);
	test_puts("/");
	test_putu(all_total);
	test_puts(all_failures ? " passed, FAILED ====\n" : " passed, all OK ====\n");
	/* 串口集成测试依赖 exec 和 exit 的进程跟踪日志。 */
	console_loglevel = CONSOLE_LOGLEVEL_ALL;
}
