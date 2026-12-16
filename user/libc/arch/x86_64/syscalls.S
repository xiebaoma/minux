#include <asm/unistd.h>

    .text
    .globl __syscall6
    .type __syscall6, @function
__syscall6:
    /*
     * System V AMD64 C 调用传参顺序为 rdi, rsi, rdx, rcx, r8, r9, 8(%rsp)。
     * Linux x86-64 syscall 约定为 rax=nr，参数依次在 rdi, rsi, rdx, r10, r8, r9。
     */
    movq    %rdi, %rax
    movq    %rsi, %rdi
    movq    %rdx, %rsi
    movq    %rcx, %rdx
    movq    %r8,  %r10
    movq    %r9,  %r8
    movq    8(%rsp), %r9
    syscall
    retq
    .size __syscall6, . - __syscall6

    .globl _exit
    .type _exit, @function
_exit:
    movl    $__NR_exit, %eax
    syscall
1:  ud2
    jmp     1b
    .size _exit, . - _exit

    .section .note.GNU-stack,"",@progbits
