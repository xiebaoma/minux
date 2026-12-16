#include <asm/unistd.h>
#include <minux/bug.h>
#include <minux/errno.h>
#include <minux/printk.h>
#include <minux/signal.h>
#include <minux/syscall.h>
#include <minux/task.h>
#include "cpu.h"
#include "paging.h"
#include "trap.h"

#define CPUID_EXT_MAX 0x80000000U
#define CPUID_EXT_FEATURES 0x80000001U
#define CPUID_SYSCALL (1U << 11)

#define MSR_EFER 0xc0000080U
#define MSR_STAR 0xc0000081U
#define MSR_LSTAR 0xc0000082U
#define MSR_FMASK 0xc0000084U
#define EFER_SCE (UINT64_C(1) << 0)

#define X86_RFLAGS_TF (UINT64_C(1) << 8)
#define X86_RFLAGS_IOPL (UINT64_C(3) << 12)
#define X86_RFLAGS_NT (UINT64_C(1) << 14)
#define X86_RFLAGS_RF (UINT64_C(1) << 16)
#define X86_RFLAGS_AC (UINT64_C(1) << 18)
#define SYSCALL_FMASK \
    (X86_RFLAGS_TF | X86_RFLAGS_IF | X86_RFLAGS_DF | X86_RFLAGS_IOPL | \
     X86_RFLAGS_NT | X86_RFLAGS_RF | X86_RFLAGS_AC)

_Static_assert(X86_KERNEL_DS == X86_KERNEL_CS + 8, "SYSCALL requires kernel DS after kernel CS");
_Static_assert(X86_USER_CS == X86_USER_DS + 8, "SYSRET requires user CS after user DS");

void x86_syscall_entry(void) __attribute__((visibility("hidden")));

const char *x86_syscall_init(void)
{
    uint32_t edx;

    if (x86_cpuid(CPUID_EXT_MAX, &edx) < CPUID_EXT_FEATURES)
        return "CPU does not support SYSCALL";
    x86_cpuid(CPUID_EXT_FEATURES, &edx);
    if (!(edx & CPUID_SYSCALL))
        return "CPU does not support SYSCALL";

    uint64_t star = ((uint64_t)(X86_USER_DS - 8) << 48) | ((uint64_t)X86_KERNEL_CS << 32);

    x86_write_msr(MSR_STAR, star);
    x86_write_msr(MSR_LSTAR, (uintptr_t)x86_syscall_entry);
    x86_write_msr(MSR_FMASK, SYSCALL_FMASK);
    x86_write_msr(MSR_EFER, x86_read_msr(MSR_EFER) | EFER_SCE);
    return NULL;
}

static long dispatch_syscall(struct pt_regs *regs)
{
    /*
     * Linux x86-64 ABI: syscall number in RAX; arguments in RDI, RSI, RDX,
     * R10, R8, R9; result returned in RAX.
     */
    switch (regs->rax) {
    case __NR_read:
        return sys_read((int)regs->rdi, regs->rsi, regs->rdx);
    case __NR_write:
        return sys_write((int)regs->rdi, regs->rsi, regs->rdx);
    case __NR_exit:
        sys_exit((int)regs->rdi);
    default:
        return -ENOSYS;
    }
}

void x86_syscall_handler(struct pt_regs *regs)
{
    struct task_struct *task = task_current();

    BUG_ON(!task || !task->mm);
    regs->rax = (uint64_t)dispatch_syscall(regs);
    if (regs->rip < X86_USER_BASE || regs->rip >= X86_USER_LIMIT) {
        pr_warn("user task %d: non-user syscall return RIP=0x%llx\n",
                task->pid, (u64)regs->rip);
        task_exit_current(SIGSEGV);
    }
}
