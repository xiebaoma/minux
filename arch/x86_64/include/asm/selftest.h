#ifndef MINUX_X86_64_SELFTEST_H
#define MINUX_X86_64_SELFTEST_H

#define ARCH_TEST_SWITCH_LOW_REG "rbx"
#define ARCH_TEST_SWITCH_HIGH_REG "r15"

void test_x86_user_paging(void);
void test_x86_power(void);

#endif
