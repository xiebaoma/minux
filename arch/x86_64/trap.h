#ifndef MINUX_X86_64_TRAP_H
#define MINUX_X86_64_TRAP_H

#define X86_KERNEL_CS 0x08
#define X86_KERNEL_DS 0x10
#define X86_USER_DS 0x1b
#define X86_USER_CS 0x23
#define X86_TSS_SELECTOR 0x28
#define X86_TSS_RSP0_OFFSET 4
#define X86_RFLAGS_IF 0x200
#define X86_RFLAGS_DF 0x400
#define X86_PT_REGS_SIZE (22 * 8)
#define X86_TRAP_METADATA_SIZE (2 * 8)

#define X86_EXCEPTION_COUNT 32
#define X86_IDT_COUNT 256
#define X86_VECTOR_PAGE_FAULT 14
#define X86_VECTOR_LAPIC_TIMER 0x20
#define X86_VECTOR_COM1 0x24
#define X86_VECTOR_LAPIC_SPURIOUS 0xff
#define X86_VECTOR_SYSCALL 0x100

#ifndef __ASSEMBLER__
#include <stdint.h>

/* Integer registers, stub metadata, then the five words pushed by the CPU. */
struct pt_regs {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector;
    uint64_t error_code;
    uint64_t rip, cs, rflags, rsp, ss;
};

void x86_trap_init(void);
const char *x86_syscall_init(void);
void x86_trap_handler(const struct pt_regs *regs);
void x86_syscall_handler(struct pt_regs *regs);
void x86_validate_user_return(const struct pt_regs *regs);
_Noreturn void x86_kernel_exception(const struct pt_regs *regs, uint64_t cr2);
#endif

#endif
