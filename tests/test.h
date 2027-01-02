/*
 * 内核自测框架（只在 `make test` 时编译）。
 *
 * 新增一组测试的步骤：
 *   1. 新建 tests/test_xxx.c，实现 void test_xxx(void)，里面用 check() 断言
 *   2. 在下面的“测试套件”列表里声明 test_xxx
 *   3. 在 tests/runner.c 的 suites[] 里加一行
 */
#ifndef _TESTS_TEST_H
#define _TESTS_TEST_H

#include <minux/types.h>

/* 记录一条断言：ok 为假时打印 [FAIL] what */
void check(bool ok, const char *what);

/* 自测输出直接使用早期控制台。 */
void test_puts(const char *s);
void selftest_report_boot_reservations(void);

/* 用物理页本身记录分配，以便在真实内存耗尽条件下测试回滚。 */
struct test_held_page;
struct test_held_page *test_hold_all_but(u64 keep);
void test_release_held(struct test_held_page *held);

/* ---- 测试套件 ---- */
void test_string(void);
void test_list(void);
void test_spinlock(void);
void test_printk(void);
void test_fdt(void);
void test_hwinfo(void);
void test_memblock(void);
void test_buddy(void);
void test_slab(void);

/* 由架构自测选择整机耗尽与开启中断场景。 */
void test_buddy_cases(bool exhaust_memory, bool enabled_irq_cases);
void test_slab_cases(bool enabled_irq_cases);
bool test_buddy_span_is_usable(u64 phys, u64 pages);

void test_skbuff(void);
void test_loopback(void);
void test_virtio_net(void);
void test_ipv4(void);
void test_arp(void);
void test_icmp_gateway(void);
void test_udp_interrupt(void);
void test_user_udp(void);
void test_user_icmp(void);
void test_user_udp_network(void);
void test_mm(void);
void test_elf(void);
void test_memory_block(void);
void test_mxfs_block(void);
void test_mxfs_space(void);
void test_mxfs_inode(void);
void test_mxfs_write(void);
void test_mxfs_readback(void);
void test_mxfs_inode_write(void);
void test_mxfs_inode_readback(void);
void test_mxfs_file(void);
void test_mxfs_lifecycle(void);
void test_mxfs_shutdown(void);
void test_mxfs_persist_boot1(void);
void test_mxfs_persist_boot2(void);
void test_mxfs_shutdown_flush_fail(void);
void test_mxfs_reboot_flush_fail(void);
void test_mxfs_vfs_write(void);
void test_mxfs_vfs_readback(void);
void test_mxfs_file_write(void);
void test_mxfs_file_readback(void);
void test_virtio_block(void);
void test_block_readback(void);
void test_rootfs(void);
int test_mount_fixture(void);
void test_initramfs(void);
void test_task(void);
void test_sched(void);
void test_preempt(void);
void test_mutex(void);
void test_user_preempt(void);
void test_user_fault(void);
void test_user_wait(void);
void test_time(void);
void test_user_time(void);
void test_user_rusage(void);
void test_poll(void);
void test_user_poll(void);
void test_user_proc(void);

#endif /* _TESTS_TEST_H */
