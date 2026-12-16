#include "user_probe.h"

.section .rodata.x86_user_probe,"a",@progbits
.globl x86_user_probe_start, x86_user_probe_end
x86_user_probe_start:

.macro probe_entry name
    .globl \name
\name:
    leaq PROBE_DATA_FROM_STACK(%rsp), %rdi
.endm

probe_entry x86_user_busy_probe
    movw %cs, %dx
    movzwq %dx, %rdx
    movq %rdx, PROBE_CS(%rdi)
    movq PROBE_SEED(%rdi), %rax
    leaq 7(%rax), %r11
    leaq 16(%rax), %r15
    std
    /* The interrupt must land on the kernel stack even with an unmapped user RSP. */
    movq PROBE_TARGET(%rdi), %rsp
.Lbusy:
    pause
    movq PROBE_REQUEST(%rdi), %rcx
    cmpq PROBE_REPLY(%rdi), %rcx
    je .Lbusy
    leaq (%rax,%r11), %r10
    addq %r15, %r10
    movq %r10, PROBE_RESULT(%rdi)
    movq %rcx, PROBE_REPLY(%rdi)
    jmp .Lbusy

probe_entry x86_user_demand_probe
    movq PROBE_TARGET(%rdi), %rsi
    movq $-1, %rax
    movq (%rsi), %rax
    movq %rax, PROBE_RESULT(%rdi)
    movq PROBE_SEED(%rdi), %rax
    movq %rax, PROBE_PAGE_BYTES(%rsi)
    movq $1, PROBE_REPLY(%rdi)
    jmp .Lspin

.macro fault_entry name
    probe_entry \name
    movq $1, PROBE_REPLY(%rdi)
    movq PROBE_TARGET(%rdi), %rsi
.endm

fault_entry x86_user_read_probe
    movq (%rsi), %rax
    jmp .Lunexpected_return

fault_entry x86_user_write_probe
    movq $1, (%rsi)
    jmp .Lunexpected_return

fault_entry x86_user_exec_probe
    callq *%rsi
    jmp .Lunexpected_return

fault_entry x86_user_ud_probe
    ud2
    jmp .Lunexpected_return

fault_entry x86_user_fp_probe
    fnop

.Lunexpected_return:
    movq $2, PROBE_REPLY(%rdi)
.Lspin:
    pause
    jmp .Lspin
x86_user_probe_end:

.section .note.GNU-stack,"",@progbits
