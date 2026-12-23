#include <minux/hwinfo.h>
#include <minux/init.h>
#include <minux/page.h>
#include <minux/panic.h>
#include <minux/printk.h>
#include <minux/reboot.h>
#include <minux/selftest.h>
#include "../paging.h"
#include "../timer.h"
#include "test.h"

#ifdef CONFIG_X86_MEMORY_TEST
void x86_run_memory_tests(void);
void x86_test_initial_allocators(void);
#elif defined(CONFIG_X86_PAGE_FAULT_TEST)
void x86_page_fault_probe(uint64_t address) __attribute__((visibility("hidden")));
#elif defined(CONFIG_X86_SCHED_TEST)
void x86_run_sched_tests(void);
#elif defined(CONFIG_X86_TIMER_TEST)
void x86_run_timer_tests(void);
#elif defined(CONFIG_X86_USER_TEST)
void x86_run_user_tests(void);
#elif defined(CONFIG_X86_IGC_TEST)
void x86_run_igc_tests(void);
#endif

void selftest_before_memory(void)
{
#ifdef CONFIG_X86_MEMORY_TEST
    selftest_report_boot_reservations();
#endif
}

void selftest_after_memory(void)
{
#ifdef CONFIG_X86_MEMORY_TEST
    x86_test_initial_allocators();
#endif
}

__noreturn void run_selftests(void)
{
#if defined(CONFIG_X86_MEMORY_TEST)
    x86_run_memory_tests();
#elif defined(CONFIG_X86_PAGE_FAULT_TEST)
    /* The old identity-mapped kernel address must fault after the high-half jump. */
    const uint64_t address = boot_hwinfo.kernel.start;

    pr_info("Minux: page fault selftest expected RIP=0x%016llx CR2=0x%016llx\n",
            (unsigned long long)(uintptr_t)x86_page_fault_probe, (unsigned long long)address);
    x86_page_fault_probe(address);
    panic("page fault selftest failed: write returned");
#else
    kernel_init_tasks();
#ifdef CONFIG_X86_SCHED_TEST
    x86_platform_prepare_timer();
    x86_run_sched_tests();
#else
    kernel_init_rootfs();
    kernel_init_irqs();

#ifdef CONFIG_X86_TIMER_TEST
    x86_run_timer_tests();
#elif defined(CONFIG_X86_USER_TEST)
    x86_run_user_tests();
#elif defined(CONFIG_X86_IGC_TEST)
    x86_run_igc_tests();
#endif
#endif
#endif
    machine_halt();
}
