/*
 * 先运行启动自测，打开设备中断后运行抢占自测并汇总。
 */
#include <asm/selftest.h>
#include <minux/selftest.h>
#include <minux/console.h>
#include <minux/block.h>
#include <minux/hwinfo.h>
#include <minux/init.h>
#include <minux/irq.h>
#include <minux/panic.h>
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
	{ "mxfs block", test_mxfs_block },
	{ "task",   test_task },
	{ "sched",  test_sched },
};

static int failures;
static int total;
static int all_failures;
static int all_total;
static bool test_net_irq;
static bool test_user_network;
static bool test_shell;
static bool test_block_reboot;
static void (*mxfs_test)(void);

static void parse_bootargs(void)
{
	char mode[32];

	if (!hwinfo_cmdline_get(&boot_hwinfo, "minux.test", mode, sizeof(mode)))
		return;
	if (strcmp(mode, "shell") == 0)
		test_shell = true;
	else if (strcmp(mode, "virtio-net") == 0)
		test_net_irq = true;
	else if (strcmp(mode, "network") == 0)
		test_user_network = true;
	else if (strcmp(mode, "block-readback") == 0)
		test_block_reboot = true;
	else if (strcmp(mode, "mxfs-lifecycle") == 0)
		mxfs_test = test_mxfs_lifecycle;
	else if (strcmp(mode, "mxfs-shutdown") == 0)
		mxfs_test = test_mxfs_shutdown;
	else if (strcmp(mode, "mxfs-persist-boot1") == 0)
		mxfs_test = test_mxfs_persist_boot1;
	else if (strcmp(mode, "mxfs-persist-boot2") == 0)
		mxfs_test = test_mxfs_persist_boot2;
	else if (strcmp(mode, "mxfs-shutdown-flush-fail") == 0)
		mxfs_test = test_mxfs_shutdown_flush_fail;
	else if (strcmp(mode, "mxfs-reboot-flush-fail") == 0)
		mxfs_test = test_mxfs_reboot_flush_fail;
	else if (strcmp(mode, "mxfs-vfs-write") == 0)
		mxfs_test = test_mxfs_vfs_write;
	else if (strcmp(mode, "mxfs-vfs-readback") == 0)
		mxfs_test = test_mxfs_vfs_readback;
	else if (strcmp(mode, "mxfs-write") == 0)
		mxfs_test = test_mxfs_write;
	else if (strcmp(mode, "mxfs-readback") == 0)
		mxfs_test = test_mxfs_readback;
	else if (strcmp(mode, "mxfs-inode-write") == 0)
		mxfs_test = test_mxfs_inode_write;
	else if (strcmp(mode, "mxfs-inode-readback") == 0)
		mxfs_test = test_mxfs_inode_readback;
	else if (strcmp(mode, "mxfs-file-write") == 0)
		mxfs_test = test_mxfs_file_write;
	else if (strcmp(mode, "mxfs-file-readback") == 0)
		mxfs_test = test_mxfs_file_readback;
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
	if (test_shell)
		return;
	test_puts("==== selftest ====\n");
	for (size_t i = 0; i < sizeof(suites) / sizeof(suites[0]); i++)
		run_suite(suites[i].name, suites[i].run);
}

static void run_rootfs_tests(void)
{
	if (test_shell || test_user_network)
		return;
	if (boot_disk)
		run_suite("block (virtio-mmio)", test_virtio_block);
	run_suite("rootfs", test_rootfs);
	run_suite("user wait", test_user_wait);
}

static void run_runtime_tests(void)
{
	if (test_user_network)
		return;
	if (test_shell) {
		console_loglevel = CONSOLE_LOGLEVEL_ALL;
		return;
	}
	run_suite("preempt", test_preempt);
	run_suite("mutex", test_mutex);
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
	if (test_shell)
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
	if (mxfs_test) {
		kernel_init_rootfs();
		kernel_init_irqs();
		if (mxfs_test == test_mxfs_write)
			run_suite("mxfs space", test_mxfs_space);
		if (mxfs_test == test_mxfs_inode_write)
			run_suite("mxfs inode", test_mxfs_inode);
		if (mxfs_test == test_mxfs_file_write)
			run_suite("mxfs file", test_mxfs_file);
		run_suite("mxfs persistence", mxfs_test);
		machine_power_off();
	}
	if (test_block_reboot) {
		kernel_init_rootfs();
		run_suite("block readback", test_block_readback);
		machine_power_off();
	}
	run_early_tests();
	kernel_init_rootfs();
	if (test_mount_fixture())
		panic("cannot mount selftest ramfs");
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
