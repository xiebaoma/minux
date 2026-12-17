#include "trap.h"

.section .rodata.x86_exceptions,"a",@progbits
.p2align 2
.globl x86_exception_offsets
.type x86_exception_offsets,@object
x86_exception_offsets:

.text
.globl x86_load_gdt
.type x86_load_gdt,@function
x86_load_gdt:
    lgdt (%rdi)
    pushq $X86_KERNEL_CS
    leaq .Lgdt_loaded(%rip), %rax
    pushq %rax
    lretq
.Lgdt_loaded:
    movw $X86_KERNEL_DS, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    xorl %eax, %eax
    movw %ax, %fs
    movw %ax, %gs
    retq
.size x86_load_gdt, . - x86_load_gdt

.macro exception vector, cpu_error=0
.Lexception_\vector:
    .if !\cpu_error
        pushq $0
    .endif
    pushq $\vector
    jmp .Ltrap_common

    .pushsection .rodata.x86_exceptions,"a",@progbits
    .long .Lexception_\vector - x86_exception_offsets
    .popsection
.endm

exception 0
exception 1
exception 2
exception 3
exception 4
exception 5
exception 6
exception 7
exception 8, 1       /* #DF */
exception 9
exception 10, 1      /* #TS */
exception 11, 1      /* #NP */
exception 12, 1      /* #SS */
exception 13, 1      /* #GP */
exception X86_VECTOR_PAGE_FAULT, 1
exception 15
exception 16
exception 17, 1      /* #AC */
exception 18
exception 19
exception 20
exception 21, 1      /* #CP */
exception 22
exception 23
exception 24
exception 25
exception 26
exception 27
exception 28
exception 29, 1      /* #VC */
exception 30, 1      /* #SX */
exception 31

.pushsection .rodata.x86_exceptions,"a",@progbits
.size x86_exception_offsets, . - x86_exception_offsets
.if (. - x86_exception_offsets) != X86_EXCEPTION_COUNT * 4
    .error "expected one entry stub per exception vector"
.endif
.popsection

.text
.globl x86_timer_irq_entry
.hidden x86_timer_irq_entry
.type x86_timer_irq_entry,@function
x86_timer_irq_entry:
    pushq $0
    pushq $X86_VECTOR_LAPIC_TIMER
    jmp .Ltrap_common
.size x86_timer_irq_entry, . - x86_timer_irq_entry

.globl x86_com1_irq_entry
.hidden x86_com1_irq_entry
.type x86_com1_irq_entry,@function
x86_com1_irq_entry:
    pushq $0
    pushq $X86_VECTOR_COM1
    jmp .Ltrap_common
.size x86_com1_irq_entry, . - x86_com1_irq_entry

.macro save_gprs
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
.endm

.Ltrap_common:
    /* From Ring 3, the hardware frame already lives on TSS.RSP0's stack. */
    save_gprs
    movq %rsp, %r12
    movq %rsp, %rdi
    andq $-16, %rsp
    cld
    call x86_trap_handler
    movq %r12, %rsp
.Ltrap_return:
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rbp
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
    addq $X86_TRAP_METADATA_SIZE, %rsp
    iretq

.globl x86_syscall_entry
.hidden x86_syscall_entry
.type x86_syscall_entry,@function
x86_syscall_entry:
    /*
     * SYSCALL leaves RSP on the user stack and saves RIP/RFLAGS in RCX/R11.
     * IA32_FMASK clears IF, TF, DF and NT so the single-core scratch slot
     * stays serialized while building a pt_regs frame on TSS.RSP0.
     */
    movq %rsp, .Lsyscall_user_rsp(%rip)
    movq x86_tss+X86_TSS_RSP0_OFFSET(%rip), %rsp
    pushq $X86_USER_DS
    pushq .Lsyscall_user_rsp(%rip)
    pushq %r11
    pushq $X86_USER_CS
    pushq %rcx
    pushq $0
    pushq $X86_VECTOR_SYSCALL
    save_gprs
    movq %rsp, %r12
    movq %rsp, %rdi
    andq $-16, %rsp
    cld
    call x86_syscall_handler
    movq %r12, %rsp
    jmp .Ltrap_return
.size x86_syscall_entry, . - x86_syscall_entry

.globl arch_enter_user
.type arch_enter_user,@function
arch_enter_user:
    leaq -X86_PT_REGS_SIZE(%rdi), %rsp
    jmp .Ltrap_return
.size arch_enter_user, . - arch_enter_user

.globl x86_spurious_irq_entry
.hidden x86_spurious_irq_entry
.type x86_spurious_irq_entry,@function
x86_spurious_irq_entry:
    /* A spurious vector has no in-service bit to acknowledge. */
    iretq
.size x86_spurious_irq_entry, . - x86_spurious_irq_entry

.bss
.p2align 3
.Lsyscall_user_rsp:
    .space 8

.section .note.GNU-stack,"",@progbits
