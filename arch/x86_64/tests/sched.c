#include <minux/buddy.h>
#include <minux/irq.h>
#include <minux/panic.h>
#include <minux/printk.h>
#include <minux/slab.h>
#include <minux/task.h>
#include <minux/timer.h>
#include "../timer.h"
#include "test.h"

static unsigned int checks;

void check(bool ok, const char *what)
{
    if (!ok)
        panic("x86 scheduler selftest failed: %s", what);
    checks++;
}

static void test_idle_irq(void)
{
    unsigned long flags = arch_local_irq_save();
    unsigned long tick = timer_ticks();

    while (timer_ticks() == tick)
        task_idle_once();
    unsigned long after_wait = arch_local_irq_save();

    check(after_wait == 0, "idle: returning from HLT preserves disabled IF");

    arch_local_irq_enable();
    tick = timer_ticks();
    while (timer_ticks() == tick)
        task_idle_once();
    after_wait = arch_local_irq_save();

    check(after_wait != 0, "idle: returning from HLT preserves enabled IF");
    arch_local_irq_restore(flags);
}

static bool count_tasks(int pid, void *arg)
{
    unsigned int *count = arg;

    (void)pid;
    (*count)++;
    return true;
}

void x86_run_sched_tests(void)
{
    unsigned long flags = arch_local_irq_save();
    u64 free_before = buddy_free_pages();
    size_t objects_before = slab_allocated_objects();
    unsigned int live = 0;

    test_task();
    pr_info("[       OK ] x86 task (%u checks)\n", checks);
    unsigned int task_checks = checks;

    test_sched();
    pr_info("[       OK ] x86 sched (%u checks)\n", checks - task_checks);

    x86_timer_start();
    arch_local_irq_enable();
    test_idle_irq();

    unsigned int prior_checks = checks;

    test_time();
    pr_info("[       OK ] x86 timed waits (%u checks)\n", checks - prior_checks);

    prior_checks = checks;
    test_preempt();
    pr_info("[       OK ] x86 preempt (%u checks)\n", checks - prior_checks);

    prior_checks = checks;
    test_mutex();
    pr_info("[       OK ] x86 mutex (%u checks)\n", checks - prior_checks);

    task_for_each_pid(0, count_tasks, &live);
    check(live == 1 && task_get_info(0, NULL), "only the boot task remains published");
    u64 free_after = buddy_free_pages();

    check(free_after == free_before && slab_allocated_objects() == objects_before,
          "all thread stacks and task descriptors are reclaimed");
    arch_local_irq_restore(flags);
    pr_info("Minux: x86 scheduler selftest passed checks=%u free_pages=%llu->%llu\n",
            checks, free_before, free_after);
}
