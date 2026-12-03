/*
 * 先运行启动自测，打开设备中断后运行抢占自测并汇总。
 */
#include <asm/selftest.h>
#include <minux/selftest.h>
#include <minux/console.h>
#include <minux/printk.h>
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
	test_puts("==== selftest ====\n");
	for (size_t i = 0; i < sizeof(suites) / sizeof(suites[0]); i++)
		run_suite(suites[i].name, suites[i].run);
}

void run_rootfs_selftests(void)
{
	run_suite("block (virtio-mmio)", test_virtio_block);
	run_suite("rootfs", test_rootfs);
	run_suite("ext2", test_ext2);
	run_suite("ext2 allocation", test_ext2_alloc);
	run_suite("ext2 direct write", test_ext2_write);
	run_suite("ext2 indirect write", test_ext2_indirect_write);
	run_suite("ext2 create", test_ext2_create);
	run_suite("ext2 truncate", test_ext2_truncate);
	run_suite("ext2 recovery", test_ext2_recovery);
	run_suite("user wait", test_user_wait);
}

void run_runtime_selftests(void)
{
	run_suite("preempt", test_preempt);
	run_suite("user preempt", test_user_preempt);
	run_suite("user fault", test_user_fault);
	test_puts("==== ");
	test_putu(all_total - all_failures);
	test_puts("/");
	test_putu(all_total);
	test_puts(all_failures ? " passed, FAILED ====\n" : " passed, all OK ====\n");

	/* 串口集成测试依赖 exec 和 exit 的进程跟踪日志。 */
	console_loglevel = CONSOLE_LOGLEVEL_ALL;
}
