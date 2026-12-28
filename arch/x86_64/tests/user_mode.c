#include <asm/unistd.h>
#include <minux/buddy.h>
#include <minux/elf.h>
#include <minux/errno.h>
#include <minux/fs.h>
#include <minux/irq.h>
#include <minux/mm.h>
#include <minux/page.h>
#include <minux/paging.h>
#include <minux/panic.h>
#include <minux/printk.h>
#include <minux/resource.h>
#include <minux/signal.h>
#include <minux/slab.h>
#include <minux/stddef.h>
#include <minux/string.h>
#include <minux/syscall.h>
#include <minux/task.h>
#include <minux/timer.h>
#include <minux/tty.h>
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
extern const char x86_user_shared_probe[];
extern const char x86_user_busy_probe[], x86_user_demand_probe[];
extern const char x86_user_read_probe[], x86_user_write_probe[], x86_user_exec_probe[];
extern const char x86_user_ud_probe[], x86_user_fp_probe[], x86_user_syscall_probe[];

struct probe_data {
    u64 seed;
    uintptr_t target;
    volatile u64 request, reply, result, cs, flags;
};

struct exit_record {
    int expected_pid;
    int reaped_pid;
    int status;
    unsigned int matches;
    unsigned int unexpected;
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
_Static_assert(offsetof(struct probe_data, flags) == PROBE_FLAGS, "probe flags offset");

static unsigned int checks;

static void record_user_exit(int pid, int status, void *arg)
{
    struct exit_record *record = arg;

    if (!record->expected_pid || pid == record->expected_pid) {
        record->reaped_pid = pid;
        record->status = status;
        record->matches++;
    } else {
        record->unexpected++;
    }
}

static void check(bool ok, const char *what)
{
    if (!ok)
        panic("x86 user-mode selftest failed: %s", what);
    checks++;
}

static struct user_probe start_probe_in(struct mm_struct *mm, const char *entry, u64 seed,
                                       uintptr_t target, unsigned int target_flags)
{
    const uintptr_t image = (uintptr_t)x86_user_probe_start;
    const size_t image_size = (uintptr_t)x86_user_probe_end - image;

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

static struct user_probe start_probe(const char *entry, u64 seed, uintptr_t target,
                                    unsigned int target_flags)
{
    return start_probe_in(mm_alloc(), entry, seed, target, target_flags);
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
    struct minux_rusage ru = {0};

    check(read && written && !probe.data->result && *(const u64 *)page_address(written) == marker,
          "read and write faults populated zero pages and retried the faulting instructions");
    check(task_getrusage(probe.task, RUSAGE_SELF, &ru) == 0 &&
          ru.ru_minflt == 2 && ru.ru_majflt == 0,
          "demand read and write faults increment the task's minor fault count");
    check(task_destroy(probe.task), "reclaim the demand-paged probe");
    put_page(probe.data_page);
}

static void test_fatal_fault(struct user_probe *survivor, struct exit_record *record,
                             const char *entry, uintptr_t target, unsigned int target_flags,
                             int expected_sig, const char *description)
{
    struct user_probe victim = start_probe(entry, 0, target, target_flags);
    unsigned long start = timer_ticks();

    *record = (struct exit_record){ .expected_pid = victim.pid };
    while (task_get_info(victim.pid, NULL) && timer_ticks() - start < PROBE_TICK_LIMIT)
        schedule();
    check(victim.data->reply == 1 && !task_get_info(victim.pid, NULL) &&
          record->matches == 1 && !record->unexpected &&
          WIFSIGNALED(record->status) && !WIFEXITED(record->status) &&
          WTERMSIG(record->status) == expected_sig,
          description);
    put_page(victim.data_page);

    u64 request = survivor->data->request + 1;

    survivor->data->request = request;
    wait_for_reply(survivor, request);
    check_busy_probe(survivor, request);
}

static void test_shared_pt_faults(struct exit_record *record)
{
    /* Keep the probe image and its writable mailbox outside the shared PTs. */
    const uintptr_t base = X86_LARGE_PAGE_SIZE, end = 3 * X86_LARGE_PAGE_SIZE;
    const size_t pages = (end - base) / PAGE_SIZE;
    struct mm_struct *parent = mm_alloc(), *child = mm_alloc();
    const unsigned int rw = VM_READ | VM_WRITE;

    check(parent && child && mm_add_vma(parent, base, end, rw) && mm_add_vma(child, base, end, rw),
          "reserve the shared test range in both address spaces");
    for (size_t i = 0; i < pages; i++) {
        struct page *page = mm_populate_page(parent, base + i * PAGE_SIZE);

        if (!page)
            panic("shared PT: failed to populate page %lu", i);
        *(u64 *)page_address(page) = i + 1;
    }
    check(x86_pgd_fork_shared(child->pgd, parent->pgd), "share the populated PTs");
    struct user_probe probe = start_probe_in(child, x86_user_shared_probe, pages, base, 0);
    struct minux_rusage ru = {0};

    wait_for_reply(&probe, 1);
    check(probe.data->result == pages * (pages + 1) / 2 &&
          task_getrusage(probe.task, RUSAGE_SELF, &ru) == 0 &&
          ru.ru_minflt == 0 && ru.ru_majflt == 0,
          "first Ring 3 read of every shared page returns the markers without faults");

    *record = (struct exit_record){ .expected_pid = probe.pid };
    probe.data->request = 2;
    unsigned long start = timer_ticks();

    while (task_get_info(probe.pid, NULL) && timer_ticks() - start < PROBE_TICK_LIMIT)
        schedule();
    struct page *first = mm_user_page(parent, base, VM_READ);

    check(record->matches == 1 && !record->unexpected && WIFSIGNALED(record->status) &&
          WTERMSIG(record->status) == SIGSEGV && first && *(u64 *)page_address(first) == 1,
          "a shared write faults before changing the parent's data");
    put_page(probe.data_page);
    mm_destroy(parent);
    pr_info("[       OK ] x86 shared PT: %lu reads, zero faults, write SIGSEGV\n", pages);
}

static void observe_faults(void *arg)
{
    (void)arg;
    unsigned long flags = arch_local_irq_save();
    struct exit_record record = {0};

    task_set_user_exit_observer(record_user_exit, &record);
    test_demand_faults();
    test_shared_pt_faults(&record);
    struct user_probe survivor = start_probe(x86_user_busy_probe, 83, USER_GAP, 0);

    wait_for_reply(&survivor, 1);
    test_fatal_fault(&survivor, &record, x86_user_read_probe, 0, 0, SIGSEGV,
                     "reading the reserved null page kills just the offender");
    test_fatal_fault(&survivor, &record, x86_user_read_probe, USER_GAP, 0, SIGSEGV,
                     "an unmapped read kills just the offender");
    test_fatal_fault(&survivor, &record, x86_user_write_probe, USER_PROTECTED, VM_READ, SIGSEGV,
                     "a write to a read-only page kills just the offender");
    test_fatal_fault(&survivor, &record, x86_user_exec_probe, USER_PROTECTED, VM_READ | VM_WRITE, SIGSEGV,
                     "executing an NX page kills just the offender");
    test_fatal_fault(&survivor, &record, x86_user_read_probe, (uintptr_t)page_address(survivor.data_page),
                     0, SIGSEGV, "a user read cannot access a shared supervisor mapping");
    test_fatal_fault(&survivor, &record, x86_user_ud_probe, 0, 0, SIGILL,
                     "an invalid opcode kills just the offender");
    test_fatal_fault(&survivor, &record, x86_user_fp_probe, 0, 0, SIGILL,
                     "floating-point use traps in an integer-only context");

    check(task_destroy(survivor.task), "reclaim the surviving probe");
    put_page(survivor.data_page);
    task_set_user_exit_observer(NULL, NULL);
    arch_local_irq_restore(flags);
    pr_info("[       OK ] x86 Ring 3 faults\n");
}

static void run_syscall_case(struct exit_record *record, u64 request_nr, u64 exit_arg,
                             int expected_code, bool has_survivor, u64 kernel_cr3)
{
    u64 free_before = buddy_free_pages();
    size_t slab_before = slab_allocated_objects();
    struct user_probe probe = start_probe(x86_user_syscall_probe, exit_arg, USER_GAP, 0);

    probe.data->request = request_nr;
    *record = (struct exit_record){ .expected_pid = probe.pid };
    check(probe.pid > 0 && task_get_info(probe.pid, NULL) && task_has_user_tasks() &&
          buddy_free_pages() < free_before && slab_allocated_objects() > slab_before,
          "syscall probe allocated PID, kernel stack, address space and descriptor");

    unsigned long start = timer_ticks();

    while (task_get_info(probe.pid, NULL) && timer_ticks() - start < PROBE_TICK_LIMIT)
        schedule();

    u64 reply = probe.data->reply;
    long result = (long)probe.data->result;
    u64 saved_flags = probe.data->flags;

    put_page(probe.data_page);

    const u64 expected_flags = X86_RFLAGS_IF | X86_RFLAGS_DF;

    if (request_nr != __NR_exit) {
        check(reply == 1 && result == -ENOSYS && (saved_flags & expected_flags) == expected_flags,
              "unknown syscall returned -ENOSYS and preserved ABI registers, unmapped RSP and RFLAGS");
    } else {
        check(reply == 1, "direct exit probe entered syscall with an unmapped user RSP");
    }

    check(record->matches == 1 && !record->unexpected &&
          WIFEXITED(record->status) && !WIFSIGNALED(record->status) &&
          WEXITSTATUS(record->status) == expected_code,
          "exit(60) reported the expected exit code to the reap path");
    check(!task_get_info(probe.pid, NULL) && (has_survivor || !task_has_user_tasks()) &&
          x86_read_cr3() == kernel_cr3 &&
          buddy_free_pages() == free_before && slab_allocated_objects() == slab_before,
          "reaping after exit(60) reclaimed PID, kernel stack, address space and task descriptor");
}

static void test_noncanonical_syscall_return(struct exit_record *record, u64 kernel_cr3, u32 nr)
{
    /* Place the syscall at the top edge so RCX becomes X86_USER_LIMIT. */
    u8 edge_code[] = {
        0xb8, 0x00, 0x00, 0x00, 0x00, /* movl $nr, %eax */
        0x0f, 0x05,                   /* syscall */
    };
    const uintptr_t page_va = X86_USER_LIMIT - PAGE_SIZE;
    u64 free_before = buddy_free_pages();
    size_t slab_before = slab_allocated_objects();
    struct mm_struct *mm = mm_alloc();

    check(mm && mm_add_vma(mm, page_va, X86_USER_LIMIT, VM_READ | VM_EXEC),
          "map the top canonical user page for boundary syscall return");

    struct page *code = mm_populate_page(mm, page_va);

    check(code != NULL, "populate the top canonical user page");
    memcpy(edge_code + 1, &nr, sizeof(nr));
    memcpy((char *)page_address(code) + PAGE_SIZE - sizeof(edge_code), edge_code, sizeof(edge_code));

    struct task_struct *task = task_create_user(mm, X86_USER_LIMIT - sizeof(edge_code), USER_GAP);

    check(task != NULL, "publish the boundary syscall probe");

    int pid = task->pid;
    unsigned long start = timer_ticks();

    *record = (struct exit_record){ .expected_pid = pid };
    while (task_get_info(pid, NULL) && timer_ticks() - start < PROBE_TICK_LIMIT)
        schedule();

    check(record->matches == 1 && !record->unexpected &&
          WIFSIGNALED(record->status) && !WIFEXITED(record->status) &&
          WTERMSIG(record->status) == SIGSEGV,
          "non-canonical syscall return RIP terminates only the user task with SIGSEGV");
    check(!task_get_info(pid, NULL) && !task_has_user_tasks() &&
          x86_read_cr3() == kernel_cr3 &&
          buddy_free_pages() == free_before && slab_allocated_objects() == slab_before,
          "boundary syscall fault reclaimed PID, stack, address space and descriptor");
}

static void test_noncanonical_user_stack(struct exit_record *record, u64 kernel_cr3)
{
    u64 free_before = buddy_free_pages();
    size_t slab_before = slab_allocated_objects();
    struct user_probe probe = start_probe(x86_user_syscall_probe, 0, X86_USER_LIMIT, 0);
    unsigned long start = timer_ticks();

    probe.data->request = __NR_fork;
    *record = (struct exit_record){ .expected_pid = probe.pid };
    while (task_has_user_tasks() && timer_ticks() - start < PROBE_TICK_LIMIT)
        schedule();
    put_page(probe.data_page);
    check(record->matches == 1 && !record->unexpected && WIFSIGNALED(record->status) &&
          WTERMSIG(record->status) == SIGSEGV, "non-canonical user RSP is rejected before fork or IRET");
    check(!task_has_user_tasks() && x86_read_cr3() == kernel_cr3 &&
          buddy_free_pages() == free_before && slab_allocated_objects() == slab_before,
          "invalid fork return frame left no child or page references");
}

static void observe_syscalls(void *arg)
{
    u64 kernel_cr3 = *(const u64 *)arg;
    unsigned long flags = arch_local_irq_save();
    struct exit_record record = {0};

    task_set_user_exit_observer(record_user_exit, &record);

    run_syscall_case(&record, 999, 42, 42, false, kernel_cr3);
    run_syscall_case(&record, 186, 0, 0, false, kernel_cr3); /* gettid is outside the supported ABI. */
    run_syscall_case(&record, (UINT64_C(1) << 32) | __NR_exit, 0x12a, 42, false, kernel_cr3);
    run_syscall_case(&record, UINT64_MAX, UINT64_MAX, 255, false, kernel_cr3);
    run_syscall_case(&record, __NR_exit, 42, 42, false, kernel_cr3);

    struct user_probe survivor = start_probe(x86_user_busy_probe, 97, USER_GAP, 0);

    wait_for_reply(&survivor, 1);
    run_syscall_case(&record, 999, 42, 42, true, kernel_cr3);

    u64 next_request = survivor.data->request + 1;

    survivor.data->request = next_request;
    wait_for_reply(&survivor, next_request);
    check_busy_probe(&survivor, next_request);
    check(task_destroy(survivor.task), "reclaim the syscall test's surviving probe");
    put_page(survivor.data_page);

    test_noncanonical_syscall_return(&record, kernel_cr3, 999);
    test_noncanonical_syscall_return(&record, kernel_cr3, __NR_fork);
    test_noncanonical_user_stack(&record, kernel_cr3);

    task_set_user_exit_observer(NULL, NULL);
    arch_local_irq_restore(flags);
    pr_info("[       OK ] x86 Ring 3 syscalls and exit reclaim\n");
}

static void run_c_probe_ok(struct exit_record *record, u64 kernel_cr3, bool has_survivor)
{
    const char *argv[4], *envp[3];
    u64 free_before = buddy_free_pages();
    size_t slab_before = slab_allocated_objects();
    int pid = 0;

    argv[0] = "/test/c-probe";
    argv[1] = "ok";
    argv[2] = "arg2";
    argv[3] = NULL;
    envp[0] = "MINUX=v4.5";
    envp[1] = "ARCH=x86_64";
    envp[2] = NULL;

    check(start_user_process(argv[0], argv, envp, "/test/input.txt", &pid) == 0 && pid > 0,
          "start static C probe ELF with /test/input.txt pre-opened on fd 0");
    *record = (struct exit_record){ .expected_pid = pid };
    check(task_get_info(pid, NULL) && task_has_user_tasks() &&
          buddy_free_pages() < free_before && slab_allocated_objects() > slab_before,
          "C probe allocated PID, mm, files, kernel stack and task descriptor");

    unsigned long start = timer_ticks();

    while (task_get_info(pid, NULL) && timer_ticks() - start < PROBE_TICK_LIMIT)
        schedule();
    check(record->matches == 1 && !record->unexpected &&
          WIFEXITED(record->status) && !WIFSIGNALED(record->status) &&
          WEXITSTATUS(record->status) == 42,
          "C probe verified argc/argv/envp, 16-byte stack, EFAULT, cross-page short I/O and main() -> 42");
    check(!task_get_info(pid, NULL) && (has_survivor || !task_has_user_tasks()) &&
          x86_read_cr3() == kernel_cr3 &&
          buddy_free_pages() == free_before && slab_allocated_objects() == slab_before,
          "reaping C probe reclaimed PID, fdtable, fs_struct, ELF mm, stack and slab objects");
}

static void run_c_probe_fault(struct exit_record *record, struct user_probe *survivor,
                              const char *mode, int expected_sig, u64 kernel_cr3,
                              const char *description)
{
    const char *argv[3], *envp[1];
    u64 free_before = buddy_free_pages();
    size_t slab_before = slab_allocated_objects();
    int pid = 0;

    argv[0] = "/test/c-probe";
    argv[1] = mode;
    argv[2] = NULL;
    envp[0] = NULL;

    check(start_user_process(argv[0], argv, envp, "/dev/console", &pid) == 0 && pid > 0,
          "start static C fault probe ELF");
    *record = (struct exit_record){ .expected_pid = pid };

    unsigned long start = timer_ticks();

    while (task_get_info(pid, NULL) && timer_ticks() - start < PROBE_TICK_LIMIT)
        schedule();
    check(record->matches == 1 && !record->unexpected &&
          WIFSIGNALED(record->status) && !WIFEXITED(record->status) &&
          WTERMSIG(record->status) == expected_sig,
          description);
    check(!task_get_info(pid, NULL) && (survivor || !task_has_user_tasks()) &&
          x86_read_cr3() == kernel_cr3 &&
          buddy_free_pages() == free_before && slab_allocated_objects() == slab_before,
          "reaping C fault probe reclaimed PID, fdtable, fs_struct, ELF mm, stack and slab objects");

    if (survivor) {
        u64 request = survivor->data->request + 1;

        survivor->data->request = request;
        wait_for_reply(survivor, request);
        check_busy_probe(survivor, request);
    }
}

static void observe_elf_io(void *arg)
{
    u64 kernel_cr3 = *(const u64 *)arg;
    unsigned long flags = arch_local_irq_save();
    struct exit_record record = {0};

    task_set_user_exit_observer(record_user_exit, &record);

    /* Case 1: launch static C /init via the standard VFS + /dev/console path. */
    u64 free_before = buddy_free_pages();
    size_t slab_before = slab_allocated_objects();
    unsigned long start = timer_ticks();

    record = (struct exit_record){ .expected_pid = 0 };
    check(start_init_process() == 0, "start static C /init ELF via start_init_process");
    while (task_has_user_tasks() && timer_ticks() - start < PROBE_TICK_LIMIT)
        schedule();
    check(record.matches == 1 && !record.unexpected && record.reaped_pid > 0 &&
          WIFEXITED(record.status) && !WIFSIGNALED(record.status) &&
          WEXITSTATUS(record.status) == 0,
          "static C /init checked stack/data/bss, wrote to /dev/console and returned 0");
    check(!task_get_info(record.reaped_pid, NULL) && !task_has_user_tasks() &&
          x86_read_cr3() == kernel_cr3 &&
          buddy_free_pages() == free_before && slab_allocated_objects() == slab_before,
          "reaping C /init reclaimed PID, fdtable, fs_struct, ELF mm, kernel stack and descriptor");

    /* Case 2: C probe verifies libc ABI, EFAULT, cross-page short I/O, and main() return 42. */
    run_c_probe_ok(&record, kernel_cr3, false);

    /* Case 3: C fault probes isolate illegal accesses while a survivor and follow-up C probe run. */
    struct user_probe survivor = start_probe(x86_user_busy_probe, 101, USER_GAP, 0);

    wait_for_reply(&survivor, 1);
    run_c_probe_fault(&record, &survivor, "fault-unmapped", SIGSEGV, kernel_cr3,
                      "C ELF reading an unmapped page faults with SIGSEGV");
    run_c_probe_fault(&record, &survivor, "fault-ro", SIGSEGV, kernel_cr3,
                      "C ELF writing read-only .rodata faults with SIGSEGV");
    run_c_probe_fault(&record, &survivor, "fault-nx", SIGSEGV, kernel_cr3,
                      "C ELF executing NX .bss faults with SIGSEGV");
    run_c_probe_fault(&record, &survivor, "fault-fp", SIGILL, kernel_cr3,
                      "C ELF executing x87 FP traps with SIGILL in integer-only mode");
    run_c_probe_fault(&record, &survivor, "fault-sse", SIGILL, kernel_cr3,
                      "C ELF executing SSE SIMD traps with SIGILL in integer-only mode");
    run_c_probe_ok(&record, kernel_cr3, true);
    check(task_destroy(survivor.task), "reclaim the C fault test's surviving probe");
    put_page(survivor.data_page);

    /* Case 4: repeated alternating normal + fault C ELF runs keep page and slab counts steady. */
    static const char fault_modes[][16] = {
        "fault-unmapped", "fault-ro", "fault-nx", "fault-fp", "fault-sse",
    };
    static const int fault_sigs[] = { SIGSEGV, SIGSEGV, SIGSEGV, SIGILL, SIGILL };

    for (size_t round = 0; round < sizeof(fault_sigs) / sizeof(fault_sigs[0]); round++) {
        run_c_probe_fault(&record, NULL, fault_modes[round], fault_sigs[round], kernel_cr3,
                          "repeated C fault probe exited with expected signal and reclaimed resources");
        run_c_probe_ok(&record, kernel_cr3, false);
    }
    check(buddy_free_pages() == free_before && slab_allocated_objects() == slab_before,
          "repeated C probe and fault runs returned to exact page and slab baseline");

    /* Case 5: verify failed ELF/stdin opens roll back cleanly without leaking resources. */
    const char *bad_argv[2], *bad_envp[1];

    bad_argv[0] = "/init";
    bad_argv[1] = NULL;
    bad_envp[0] = NULL;
    check(start_user_process("/test/input.txt", bad_argv, bad_envp, "/dev/console", NULL) == -ENOEXEC &&
          start_user_process("/test/missing", bad_argv, bad_envp, "/dev/console", NULL) == -ENOENT &&
          start_user_process("/init", bad_argv, bad_envp, "/test/missing", NULL) == -ENOENT &&
          buddy_free_pages() == free_before && slab_allocated_objects() == slab_before,
          "failed ELF load and stdin open returned expected errors with zero leaks");

    task_set_user_exit_observer(NULL, NULL);
    arch_local_irq_restore(flags);
    pr_info("[       OK ] x86 initramfs C ELF, libc I/O and fault isolation\n");
}

static void test_shell_abi(void)
{
    static const char paths[][24] = {
        "/test/c-probe", "/test/mmap", "/test/signals", "/test/time", "/test/poll", "/test/libc",
        "/test/rusage",
    };
    struct path saved_root = vfs_root;
    u64 free_before = buddy_free_pages();
    size_t objects_before = slab_allocated_objects();
    struct exit_record record = {0};

    /* Use a separate ramfs for writable probes and reclaim all cached paths afterwards. */
    check(rootfs_init(NULL) == 0, "mount a private initramfs for the shell ABI tests");
    task_set_user_exit_observer(record_user_exit, &record);
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        const char *argv[3], *envp[1];
        const char *stdin_path = i == 0 ? "/test/input.txt" : "/dev/console";
        int pid = 0;

        argv[0] = paths[i];
        argv[1] = i == 0 ? "shell-abi" : NULL;
        argv[2] = NULL;
        envp[0] = NULL;
        check(start_user_process(paths[i], argv, envp, stdin_path, &pid) == 0,
              "start the shell ABI probe");
        record = (struct exit_record){ .expected_pid = pid };
        unsigned long start = timer_ticks();

        while (task_has_user_tasks() && timer_ticks() - start < 10 * TIMER_HZ)
            task_idle_once();
        if (record.status || !record.matches || task_has_user_tasks())
            pr_err("x86 ABI probe %s exit=0x%x matches=%u\n", paths[i], record.status, record.matches);
        check(record.matches == 1 && record.status == 0 && !task_has_user_tasks(),
              "shell ABI probe passed and all of its processes exited");
        pr_info("[       OK ] x86 ABI %s\n", paths[i]);
    }
    task_set_user_exit_observer(NULL, NULL);
    tty_set_fg_pgrp(0);
    struct vfsmount *private_mnt = vfs_root.mnt;

    vfs_set_root(&saved_root);
    vfs_umount_tree(private_mnt);
    check(buddy_free_pages() == free_before && slab_allocated_objects() == objects_before,
          "shell ABI tests reclaimed all process and private filesystem allocations");
}

void x86_run_user_tests(void)
{
    unsigned long flags = arch_local_irq_save();
    struct inode *inode = NULL;

    check(root_inode && vfs_root.mnt, "mount embedded initramfs and /dev/console");
    /* Warm the shared rootfs dentries before measuring any test allocations. */
    check(!vfs_lookup(root_inode, "/init", &inode) &&
          !vfs_lookup(root_inode, "/dev/console", &inode) &&
          !vfs_lookup(root_inode, "/test/c-probe", &inode) &&
          !vfs_lookup(root_inode, "/test/input.txt", &inode),
          "locate /init, /dev/console, /test/c-probe and /test/input.txt in initramfs");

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

    check(task_create_named("user-syscall", observe_syscalls, &test.kernel_cr3) != NULL,
          "start the syscall observer");
    task_idle_once();

    check(task_create_named("user-elf-io", observe_elf_io, &test.kernel_cr3) != NULL,
          "start the ELF and I/O observer");
    task_idle_once();

    u64 free_after = buddy_free_pages();

    check(!task_has_user_tasks() && x86_read_cr3() == test.kernel_cr3 &&
          free_after == free_before && slab_allocated_objects() == objects_before,
          "all task stacks, page tables, data pages and task descriptors were returned");
    test_shell_abi();
    arch_local_irq_restore(flags);
    pr_info("Minux: x86 user-mode selftest passed checks=%u free_pages=%llu->%llu\n",
            checks, free_before, free_after);
}
