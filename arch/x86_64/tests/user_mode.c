#include <minux/buddy.h>
#include <minux/irq.h>
#include <minux/mm.h>
#include <minux/page.h>
#include <minux/paging.h>
#include <minux/panic.h>
#include <minux/printk.h>
#include <minux/slab.h>
#include <minux/stddef.h>
#include <minux/string.h>
#include <minux/task.h>
#include <minux/timer.h>
#include "../paging.h"
#include "../trap.h"
#include "user_probe.h"

#define USER_CODE X86_USER_BASE
#define USER_DATA (USER_CODE + PAGE_SIZE)
#define USER_STACK (USER_DATA + PAGE_SIZE)
#define USER_STACK_TOP (USER_STACK + PAGE_SIZE)
#define USER_DEMAND (USER_STACK_TOP + PAGE_SIZE)
#define USER_PROTECTED (USER_DEMAND + 2 * PAGE_SIZE)
#define USER_GAP (USER_PROTECTED + PAGE_SIZE)
#define PROBE_TICK_LIMIT 6

extern const char x86_user_probe_start[], x86_user_probe_end[];
extern const char x86_user_busy_probe[], x86_user_demand_probe[];
extern const char x86_user_read_probe[], x86_user_write_probe[], x86_user_exec_probe[];
extern const char x86_user_ud_probe[], x86_user_fp_probe[];

struct probe_data {
    u64 seed;
    uintptr_t target;
    volatile u64 request, reply, result, cs;
};

struct user_probe {
    int pid;
    struct task_struct *task;
    struct page *data_page;
    struct probe_data *data;
};

_Static_assert(PAGE_SIZE == PROBE_PAGE_BYTES, "probe page size");
_Static_assert(USER_STACK_TOP + PROBE_DATA_FROM_STACK == USER_DATA, "probe data address");
_Static_assert(offsetof(struct probe_data, seed) == PROBE_SEED, "probe seed offset");
_Static_assert(offsetof(struct probe_data, target) == PROBE_TARGET, "probe target offset");
_Static_assert(offsetof(struct probe_data, request) == PROBE_REQUEST, "probe request offset");
_Static_assert(offsetof(struct probe_data, reply) == PROBE_REPLY, "probe reply offset");
_Static_assert(offsetof(struct probe_data, result) == PROBE_RESULT, "probe result offset");
_Static_assert(offsetof(struct probe_data, cs) == PROBE_CS, "probe CS offset");

static unsigned int checks;

static void check(bool ok, const char *what)
{
    if (!ok)
        panic("x86 user-mode selftest failed: %s", what);
    checks++;
}

static struct user_probe start_probe(const char *entry, u64 seed, uintptr_t target,
                                    unsigned int target_flags)
{
    const uintptr_t image = (uintptr_t)x86_user_probe_start;
    const size_t image_size = (uintptr_t)x86_user_probe_end - image;
    struct mm_struct *mm = mm_alloc();

    check(mm && image_size <= PAGE_SIZE, "allocate an address space for the probe image");
    check(mm_add_vma(mm, USER_CODE, USER_DATA, VM_READ | VM_EXEC) &&
          mm_add_vma(mm, USER_DATA, USER_STACK_TOP, VM_READ | VM_WRITE),
          "reserve code, data and stack pages");

    struct page *code = mm_populate_page(mm, USER_CODE);
    struct page *data = mm_populate_page(mm, USER_DATA);

    check(code && data && mm_populate_page(mm, USER_STACK), "populate the initial user pages");
    memcpy(page_address(code), x86_user_probe_start, image_size);

    if (target_flags) {
        size_t span = (target_flags & VM_ANON) ? 2 * PAGE_SIZE : PAGE_SIZE;

        check(mm_add_vma(mm, target, target + span, target_flags) != NULL, "reserve the target VMA");
        if (!(target_flags & VM_ANON)) {
            struct page *page = mm_populate_page(mm, target);

            check(page != NULL, "populate the protected test page");
            /* A return instruction lets the execute probe flag an unexpected success. */
            *(u8 *)page_address(page) = 0xc3;
        }
    }

    struct probe_data *mailbox = page_address(data);

    mailbox->seed = seed;
    mailbox->target = target;
    mailbox->request = 1;
    check(get_page(data), "keep observations after the task releases its mappings");

    struct task_struct *task = task_create_user(mm, USER_CODE + (uintptr_t)entry - image, USER_STACK_TOP);

    check(task != NULL, "publish the user task");
    return (struct user_probe){ .pid = task->pid, .task = task, .data_page = data, .data = mailbox };
}

static void wait_for_reply(const struct user_probe *probe, u64 reply)
{
    unsigned long start = timer_ticks();

    while (probe->data->reply != reply && task_get_info(probe->pid, NULL) &&
           timer_ticks() - start < PROBE_TICK_LIMIT)
        schedule();
    check(probe->data->reply == reply && task_get_info(probe->pid, NULL), "the user probe remains runnable");
}

static void check_busy_probe(const struct user_probe *probe, u64 request)
{
    check(task_get_info(probe->pid, NULL) && probe->data->reply == request &&
          probe->data->result == 3 * probe->data->seed + 23 && probe->data->cs == X86_USER_CS,
          "the Ring 3 loop answered using its private data and retained GPRs");

    const struct task_struct *task = probe->task;
    const char *stack = page_address(task->stack_page);
    const struct pt_regs *regs = (const void *)(stack + (PAGE_SIZE << TASK_STACK_ORDER) - sizeof(*regs));
    const u64 user_flags = X86_RFLAGS_IF | X86_RFLAGS_DF;

    check((uintptr_t)task->context >= (uintptr_t)stack && (uintptr_t)task->context < (uintptr_t)regs &&
          regs->vector == X86_VECTOR_LAPIC_TIMER && regs->cs == X86_USER_CS && regs->ss == X86_USER_DS &&
          regs->rsp == probe->data->target && (regs->rflags & user_flags) == user_flags,
          "the LAPIC frame and suspended context are on the owning task's kernel stack");
}

struct preempt_test {
    struct user_probe workers[2];
    u64 kernel_cr3;
    unsigned long start;
};

static void observe_preemption(void *arg)
{
    struct preempt_test *test = arg;
    unsigned long flags = arch_local_irq_save();

    for (size_t i = 0; i < 2; i++) {
        wait_for_reply(&test->workers[i], 1);
        check_busy_probe(&test->workers[i], 1);
    }
    check(timer_ticks() - test->start >= 2, "both busy user tasks yielded to LAPIC ticks");
    for (size_t i = 0; i < 2; i++)
        test->workers[i].data->request = 2;

    unsigned long start = timer_ticks();

    schedule();
    for (size_t i = 0; i < 2; i++) {
        wait_for_reply(&test->workers[i], 2);
        check_busy_probe(&test->workers[i], 2);
        check(task_destroy(test->workers[i].task), "destroy a preempted user task");
        put_page(test->workers[i].data_page);
    }
    check(timer_ticks() - start >= 2 && x86_read_cr3() == test->kernel_cr3,
          "both tasks ran again and the observer recovered the kernel page table");
    arch_local_irq_restore(flags);
    pr_info("[       OK ] x86 Ring 3 preemption\n");
}

static void test_demand_faults(void)
{
    const u64 marker = 0xa5a5;
    struct user_probe probe = start_probe(x86_user_demand_probe, marker, USER_DEMAND,
                                         VM_READ | VM_WRITE | VM_ANON);

    check(!arch_pgd_user_page(probe.task->mm->pgd, USER_DEMAND, NULL) &&
          !arch_pgd_user_page(probe.task->mm->pgd, USER_DEMAND + PAGE_SIZE, NULL),
          "the anonymous region starts without physical pages");
    wait_for_reply(&probe, 1);

    struct arch_pgd *pgd = probe.task->mm->pgd;
    struct page *read = arch_pgd_user_page(pgd, USER_DEMAND, NULL);
    struct page *written = arch_pgd_user_page(pgd, USER_DEMAND + PAGE_SIZE, NULL);

    check(read && written && !probe.data->result && *(const u64 *)page_address(written) == marker,
          "read and write faults populated zero pages and retried the faulting instructions");
    check(task_destroy(probe.task), "reclaim the demand-paged probe");
    put_page(probe.data_page);
}

static void test_fatal_fault(struct user_probe *survivor, const char *entry, uintptr_t target,
                             unsigned int target_flags, const char *description)
{
    struct user_probe victim = start_probe(entry, 0, target, target_flags);
    unsigned long start = timer_ticks();

    while (task_get_info(victim.pid, NULL) && timer_ticks() - start < PROBE_TICK_LIMIT)
        schedule();
    check(victim.data->reply == 1 && !task_get_info(victim.pid, NULL), description);
    put_page(victim.data_page);

    u64 request = survivor->data->request + 1;

    survivor->data->request = request;
    wait_for_reply(survivor, request);
    check_busy_probe(survivor, request);
}

static void observe_faults(void *arg)
{
    (void)arg;
    unsigned long flags = arch_local_irq_save();

    test_demand_faults();
    struct user_probe survivor = start_probe(x86_user_busy_probe, 83, USER_GAP, 0);

    wait_for_reply(&survivor, 1);
    test_fatal_fault(&survivor, x86_user_read_probe, USER_GAP, 0, "an unmapped read kills just the offender");
    test_fatal_fault(&survivor, x86_user_write_probe, USER_PROTECTED, VM_READ,
                     "a write to a read-only page kills just the offender");
    test_fatal_fault(&survivor, x86_user_exec_probe, USER_PROTECTED, VM_READ | VM_WRITE,
                     "executing an NX page kills just the offender");
    test_fatal_fault(&survivor, x86_user_read_probe, (uintptr_t)page_address(survivor.data_page), 0,
                     "a user read cannot access a shared supervisor mapping");
    test_fatal_fault(&survivor, x86_user_ud_probe, 0, 0, "an invalid opcode kills just the offender");
    test_fatal_fault(&survivor, x86_user_fp_probe, 0, 0, "floating-point use traps in an integer-only context");

    check(task_destroy(survivor.task), "reclaim the surviving probe");
    put_page(survivor.data_page);
    arch_local_irq_restore(flags);
    pr_info("[       OK ] x86 Ring 3 faults\n");
}

void x86_run_user_tests(void)
{
    unsigned long flags = arch_local_irq_save();
    u64 free_before = buddy_free_pages();
    size_t objects_before = slab_allocated_objects();
    struct preempt_test test = { .kernel_cr3 = x86_read_cr3() };

    test.workers[0] = start_probe(x86_user_busy_probe, 29, USER_GAP, 0);
    test.workers[1] = start_probe(x86_user_busy_probe, 47, USER_GAP + 64, 0);
    check(task_create_named("user-preempt", observe_preemption, &test) != NULL, "start the preemption observer");
    test.start = timer_ticks();
    task_idle_once();

    check(task_create_named("user-faults", observe_faults, NULL) != NULL, "start the fault observer");
    task_idle_once();

    u64 free_after = buddy_free_pages();

    check(!task_has_user_tasks() && x86_read_cr3() == test.kernel_cr3 &&
          free_after == free_before && slab_allocated_objects() == objects_before,
          "all task stacks, page tables, data pages and task descriptors were returned");
    arch_local_irq_restore(flags);
    pr_info("Minux: x86 user-mode selftest passed checks=%u free_pages=%llu->%llu\n",
            checks, free_before, free_after);
}
