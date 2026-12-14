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
    jmp .Lexception_common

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

.Lexception_common:
    movq %cr2, %rsi
    movq %rsp, %rdi
    cld
    andq $-16, %rsp
    call x86_exception_handler
    ud2

.pushsection .rodata.x86_exceptions,"a",@progbits
.size x86_exception_offsets, . - x86_exception_offsets
.if (. - x86_exception_offsets) != X86_EXCEPTION_COUNT * 4
    .error "expected one entry stub per exception vector"
.endif
.popsection

.section .note.GNU-stack,"",@progbits
