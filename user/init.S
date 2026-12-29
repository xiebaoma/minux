#include <asm/unistd.h>

    .section .rodata
sh_path: .asciz "/bin/sh"
sh_env:  .asciz "PATH=/bin"
    .balign 8
sh_argv: .dword sh_path, 0
sh_envp: .dword sh_env, 0

    .text
    .globl _start
_start:
    la a0, sh_path
    la a1, sh_argv
    la a2, sh_envp
    li a7, __NR_execve
    ecall

    li a0, 1
    li a7, __NR_exit
    ecall
