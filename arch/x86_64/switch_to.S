#include "trap.h"

    .equ SWITCH_RIP, 6 * 8
    .equ FIRST_RETURN_ADDRESS, SWITCH_RIP + 8
    .equ FIRST_FRAME_SIZE, FIRST_RETURN_ADDRESS + 8

    .text
    .globl arch_init_thread
    .type arch_init_thread,@function
arch_init_thread:
    /* Match the six saved registers and resume RIP consumed by arch_switch_to. */
    andq $-16, %rdi
    leaq -FIRST_FRAME_SIZE(%rdi), %rax
    xorl %edx, %edx
    movq %rdx, 0(%rax)   /* r15 */
    movq %rdx, 8(%rax)   /* r14 */
    movq %rdx, 16(%rax)  /* r13 */
    movq %rdx, 24(%rax)  /* r12 */
    movq %rdx, 32(%rax)  /* rbp */
    movq %rdx, 40(%rax)  /* rbx */
    movq %rsi, SWITCH_RIP(%rax)
    /* The synthetic return address leaves RSP + 8 aligned at C entry. */
    movq %rdx, FIRST_RETURN_ADDRESS(%rax)
    retq
    .size arch_init_thread, . - arch_init_thread

    .globl arch_switch_to
    .type arch_switch_to,@function
arch_switch_to:
    /* The caller serializes the switch with IF clear and restores its own IF. */
    movq %rdx, x86_tss+X86_TSS_RSP0_OFFSET(%rip)
    pushq %rbx
    pushq %rbp
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, (%rdi)
    movq %rsi, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbp
    popq %rbx
    retq
    .size arch_switch_to, . - arch_switch_to

    .section .note.GNU-stack,"",@progbits
