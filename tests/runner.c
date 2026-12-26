/*
 * 先运行启动自测，打开设备中断后运行抢占自测并汇总。
 */
#include <asm/selftest.h>
#include <minux/selftest.h>
#include <minux/console.h>
#include <minux/fs.h>
#include <minux/hwinfo.h>
#include <minux/init.h>
#include <minux/irq.h>
#include <minux/printk.h>
#include <minux/reboot.h>
#include <minux/string.h>
#include <minux/task.h>
#include <minux/timer.h>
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
	{ "hwinfo", test_hwinfo },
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

static void parse_bootargs(void)
{
	char mode[32];

	if (!hwinfo_cmdline_get(&boot_hwinfo, "minux.test", mode, sizeof(mode)))
		return;
	if (strcmp(mode, "ext2-write") == 0)
		ext2_persistence = EXT2_PERSIST_WRITE;
	else if (strcmp(mode, "ext2-verify") == 0)
		ext2_persistence = EXT2_PERSIST_VERIFY;
	else if (strcmp(mode, "ext2-shell") == 0)
		ext2_persistence = EXT2_PERSIST_SHELL;
	else if (strcmp(mode, "virtio-net") == 0)
		test_net_irq = true;
	else if (strcmp(mode, "network") == 0)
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

static void run_early_tests(void)
{
	if (ext2_persistence == EXT2_PERSIST_SHELL)
		return;
	test_puts("==== selftest ====\n");
	for (size_t i = 0; i < sizeof(suites) / sizeof(suites[0]); i++)
		run_suite(suites[i].name, suites[i].run);
}

static void run_rootfs_tests(void)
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

static void run_runtime_tests(void)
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
	run_suite("user rusage", test_user_rusage);
	run_suite("poll", test_poll);
	run_suite("user poll", test_user_poll);
	run_suite("procfs", test_user_proc);
	if (test_net_irq)
		run_suite("virtio-net", test_virtio_net);
}

static void run_network_tests(void)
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

void selftest_before_memory(void)
{
	selftest_report_boot_reservations();
}

void selftest_after_memory(void)
{
}

__noreturn void run_selftests(void)
{
	parse_bootargs();
	kernel_init_tasks();
	run_early_tests();
	kernel_init_rootfs();
	run_rootfs_tests();
	kernel_init_irqs();
	run_runtime_tests();
	kernel_start_network();
	run_network_tests();

	/* 串口回归的计时窗口从 /init 启动开始。 */
	unsigned long flags = arch_local_irq_save();
	unsigned long shell_start = timer_ticks();

	kernel_start_init();
	arch_local_irq_restore(flags);

	bool reported_tick = false;

	for (;;) {
		unsigned long current;

		task_idle_once();
		if (ext2_persistence == EXT2_PERSIST_SHELL && !task_has_user_tasks()) {
			struct vfsmount *mnt = vfs_root.mnt;

			vfs_set_root(NULL);
			vfs_umount_tree(mnt);
			machine_power_off();
		}
		current = timer_ticks() - shell_start;
		if (!reported_tick && current >= TIMER_HZ) {
			pr_info("timer: %u ticks\n", TIMER_HZ);
			reported_tick = true;
		}
		/* 保留第二次定时器检查，让完整的串口脚本先执行到 shell 退出。 */
		if (current >= 2 * TIMER_HZ && !task_has_user_tasks()) {
			pr_info("timer: %lu ticks\n", current);
			machine_power_off();
		}
		if (current >= 15 * TIMER_HZ)
			machine_power_off();
	}
}
