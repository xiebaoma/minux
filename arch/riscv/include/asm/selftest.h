#ifndef _ASM_RISCV_SELFTEST_H
#define _ASM_RISCV_SELFTEST_H

#include <minux/types.h>

struct block_device;

void test_hwinfo_riscv(void);
void test_sv39(void);
struct block_device *arch_probe_test_disk(size_t index);

/* 插入启动自测阶段，位于 slab 和通用 mm 测试之间。 */
#define ARCH_EARLY_TEST_SUITES { "hwinfo-riscv", test_hwinfo_riscv }, { "sv39", test_sv39 },

#define ARCH_TEST_SWITCH_LOW_REG "s1"
#define ARCH_TEST_SWITCH_HIGH_REG "s11"

#endif
