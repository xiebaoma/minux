    .text
    .globl _start
    .type _start, @function
_start:
    /*
     * exec 已将 rsp 对齐到 16 字节。栈上依次为 argc、argv[]、NULL、envp[]。
     * 按 System V AMD64 ABI 在 call main 前保持 rsp 16 字节对齐。
     */
    xorl    %ebp, %ebp
    movq    0(%rsp), %rdi           /* argc */
    leaq    8(%rsp), %rsi           /* argv */
    leaq    8(%rsi,%rdi,8), %rdx    /* envp = &argv[argc + 1] */
    movq    %rdx, environ(%rip)
    call    main
    movl    %eax, %edi
    call    _exit
    ud2
    .size _start, . - _start

    .section .note.GNU-stack,"",@progbits
