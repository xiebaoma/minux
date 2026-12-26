#include <asm/unistd.h>
#include <minux/bug.h>
#include <minux/errno.h>
#include <minux/mman.h>
#include <minux/signal.h>
#include <minux/syscall.h>
#include <minux/task.h>
#include "cpu.h"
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
    case __NR_close:
        return sys_close((int)regs->rdi);
    case __NR_fstat:
        return sys_fstat((int)regs->rdi, regs->rsi);
    case __NR_lseek:
        return sys_lseek((int)regs->rdi, (ssize_t)regs->rsi, (unsigned int)regs->rdx);
    case __NR_mmap:
        /* Present x86 user pages are readable; reject execute-only mappings. */
        if ((int)regs->rdx == PROT_EXEC)
            return -EINVAL;
        return sys_mmap(regs->rdi, regs->rsi, (int)regs->rdx,
                        (int)regs->r10, (int)regs->r8, regs->r9);
    case __NR_munmap:
        return sys_munmap(regs->rdi, regs->rsi);
    case __NR_rt_sigaction:
        return sys_rt_sigaction((int)regs->rdi, regs->rsi, regs->rdx, regs->r10);
    case __NR_rt_sigprocmask:
        return sys_rt_sigprocmask((int)regs->rdi, regs->rsi, regs->rdx, regs->r10);
    case __NR_ioctl:
        return sys_ioctl((int)regs->rdi, (unsigned int)regs->rsi, regs->rdx);
    case __NR_nanosleep:
        return sys_nanosleep(regs->rdi, regs->rsi);
    case __NR_getpid:
        return sys_getpid();
    case __NR_socket:
        return sys_socket((int)regs->rdi, (int)regs->rsi, (int)regs->rdx);
    case __NR_sendto:
        return sys_sendto((int)regs->rdi, regs->rsi, regs->rdx,
                          (unsigned int)regs->r10, regs->r8, (unsigned int)regs->r9);
    case __NR_recvfrom:
        return sys_recvfrom((int)regs->rdi, regs->rsi, regs->rdx,
                            (unsigned int)regs->r10, regs->r8, regs->r9);
    case __NR_bind:
        return sys_bind((int)regs->rdi, regs->rsi, (unsigned int)regs->rdx);
    case __NR_clone:
        return sys_clone(regs->rdi, regs->rsi, regs);
    case __NR_fork:
        return sys_clone(SIGCHLD, 0, regs);
    case __NR_execve:
        return sys_execve(regs->rdi, regs->rsi, regs->rdx, regs);
    case __NR_exit:
        sys_exit((int)regs->rdi);
    case __NR_wait4:
        return sys_wait4((int)regs->rdi, regs->rsi, (int)regs->rdx, regs->r10);
    case __NR_kill:
        return sys_kill((int)regs->rdi, (int)regs->rsi);
    case __NR_fcntl:
        return sys_fcntl((int)regs->rdi, (unsigned int)regs->rsi, (unsigned int)regs->rdx);
    case __NR_getcwd:
        return sys_getcwd(regs->rdi, regs->rsi);
    case __NR_chdir:
        return sys_chdir(regs->rdi);
    case __NR_fchdir:
        return sys_fchdir((int)regs->rdi);
    case __NR_getrusage:
        return sys_getrusage((int)regs->rdi, regs->rsi);
    case __NR_setpgid:
        return sys_setpgid((int)regs->rdi, (int)regs->rsi);
    case __NR_getpgid:
        return sys_getpgid((int)regs->rdi);
    case __NR_rt_sigpending:
        return sys_rt_sigpending(regs->rdi, regs->rsi);
    case __NR_reboot:
        return sys_reboot((int)regs->rdi, (int)regs->rsi,
                          (unsigned int)regs->rdx, regs->r10);
    case __NR_getdents64:
        return sys_getdents64((int)regs->rdi, regs->rsi, regs->rdx);
    case __NR_clock_gettime:
        return sys_clock_gettime((int)regs->rdi, regs->rsi);
    case __NR_openat:
        return sys_openat((int)regs->rdi, regs->rsi, (int)regs->rdx, (unsigned int)regs->r10);
    case __NR_mkdirat:
        return sys_mkdirat((int)regs->rdi, regs->rsi, (unsigned int)regs->rdx);
    case __NR_newfstatat:
        return sys_newfstatat((int)regs->rdi, regs->rsi, regs->rdx, (int)regs->r10);
    case __NR_unlinkat:
        return sys_unlinkat((int)regs->rdi, regs->rsi, (int)regs->rdx);
    case __NR_ppoll:
        return sys_ppoll(regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8);
    case __NR_dup3:
        return sys_dup3((int)regs->rdi, (int)regs->rsi, (int)regs->rdx);
    case __NR_pipe2:
        return sys_pipe2(regs->rdi, (int)regs->rsi);
    case __NR_renameat2:
        return sys_renameat2((int)regs->rdi, regs->rsi, (int)regs->rdx,
                             regs->r10, (unsigned int)regs->r8);
    default:
        return -ENOSYS;
    }
}

void x86_syscall_handler(struct pt_regs *regs)
{
    struct task_struct *task = task_current();

    BUG_ON(!task || !task->mm);
    /* Fork copies this frame, so validate the return address before dispatch. */
    x86_validate_user_return(regs);
    regs->rax = (uint64_t)dispatch_syscall(regs);
    signal_deliver_pending();
}
