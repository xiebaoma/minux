/* 自测镜像的启动入口及运行时测试接口。 */
#ifndef _MINUX_SELFTEST_H
#define _MINUX_SELFTEST_H

#ifdef CONFIG_SELFTEST
#include <minux/compiler.h>
#include <minux/types.h>

void selftest_before_memory(void);
void selftest_after_memory(void);
void run_selftests(void) __noreturn;
bool selftest_net_queues_empty(void);
long selftest_user_copy(uintptr_t to, uintptr_t from, size_t size);
long selftest_user_wait(unsigned long action);
#endif

#endif /* _MINUX_SELFTEST_H */
