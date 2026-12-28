#include <asm/unistd.h>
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

/* Report the first read pass from a private mailbox, then try one shared store. */
probe_entry x86_user_shared_probe
    movq PROBE_TARGET(%rdi), %rsi
    movq PROBE_SEED(%rdi), %rcx
    xorq %rax, %rax
.Lread_shared:
    addq (%rsi), %rax
    addq $PROBE_PAGE_BYTES, %rsi
    loop .Lread_shared
    movq %rax, PROBE_RESULT(%rdi)
    movq $1, PROBE_REPLY(%rdi)
.Lwait_write:
    pause
    cmpq $2, PROBE_REQUEST(%rdi)
    jne .Lwait_write
    movq PROBE_TARGET(%rdi), %rsi
    movq $-1, (%rsi)
    movq $2, PROBE_REPLY(%rdi)
    jmp .Lspin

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

probe_entry x86_user_syscall_probe
    movq PROBE_REQUEST(%rdi), %rax
    cmpq $__NR_exit, %rax
    je .Lsyscall_do_exit

    /* Keep USER_DATA in RDI and mapped stack in RBP while pointing RSP at an unmapped page. */
    movq %rsp, %rbp
    movq PROBE_TARGET(%rdi), %rsp
    movq $0x1111222233334444, %rbx
    movq $0x2222333344445555, %rsi
    movq $0x3333444455556666, %rdx
    movq $0x4444555566667777, %r8
    movq $0x5555666677778888, %r9
    movq $0x6666777788889999, %r10
    movq $0x777788889999aaaa, %r12
    movq $0x88889999aaaabbbb, %r13
    movq $0x9999aaaabbbbcccc, %r14
    movq $0xaaaabbbbccccdddd, %r15
    std
    syscall

    movq %rax, PROBE_RESULT(%rdi)
    cmpq PROBE_TARGET(%rdi), %rsp
    jne .Lsyscall_reg_bad
    movq %rbp, %rsp
    pushfq
    popq %rcx
    cld
    movq %rcx, PROBE_FLAGS(%rdi)

    leaq PROBE_DATA_FROM_STACK(%rbp), %rcx
    cmpq %rcx, %rdi
    jne .Lsyscall_reg_bad
    movq $0x1111222233334444, %rcx
    cmpq %rcx, %rbx
    jne .Lsyscall_reg_bad
    movq $0x2222333344445555, %rcx
    cmpq %rcx, %rsi
    jne .Lsyscall_reg_bad
    movq $0x3333444455556666, %rcx
    cmpq %rcx, %rdx
    jne .Lsyscall_reg_bad
    movq $0x4444555566667777, %rcx
    cmpq %rcx, %r8
    jne .Lsyscall_reg_bad
    movq $0x5555666677778888, %rcx
    cmpq %rcx, %r9
    jne .Lsyscall_reg_bad
    movq $0x6666777788889999, %rcx
    cmpq %rcx, %r10
    jne .Lsyscall_reg_bad
    movq $0x777788889999aaaa, %rcx
    cmpq %rcx, %r12
    jne .Lsyscall_reg_bad
    movq $0x88889999aaaabbbb, %rcx
    cmpq %rcx, %r13
    jne .Lsyscall_reg_bad
    movq $0x9999aaaabbbbcccc, %rcx
    cmpq %rcx, %r14
    jne .Lsyscall_reg_bad
    movq $0xaaaabbbbccccdddd, %rcx
    cmpq %rcx, %r15
    jne .Lsyscall_reg_bad

.Lsyscall_do_exit:
    movq $1, PROBE_REPLY(%rdi)
    movq PROBE_TARGET(%rdi), %rsp
    movq PROBE_SEED(%rdi), %rdi
    movl $__NR_exit, %eax
    syscall
    ud2

.Lsyscall_reg_bad:
    cld
    movq $2, PROBE_REPLY(%rdi)
    movq PROBE_SEED(%rdi), %rdi
    movl $__NR_exit, %eax
    syscall
    ud2
x86_user_probe_end:

.section .note.GNU-stack,"",@progbits
