#include <asm/unistd.h>
#include <uapi/minux/errno.h>

.section .rodata
expected_argv0:
    .asciz "/init"
expected_argv1:
    .asciz "read-fd0"
expected_env0:
    .asciz "MINUX=v4.5"
init_msg:
    .ascii "Minux x86-64: /init stdout via /dev/console\n"
init_msg_end:
read_prefix:
    .ascii "Minux x86-64: /init read(0) matched: "
read_prefix_end:
expected_input:
    .ascii "minux v4.5 initramfs read ok\n"
expected_input_end:

.section .data
.p2align 3
data_magic:
    .quad 0x1122334455667788

.section .bss
.p2align 4
bss_buf:
    .space 4200

.section .text
.globl _start
.type _start,@function
_start:
    /* System V AMD64 ABI requires 16-byte stack alignment at _start. */
    testq $15, %rsp
    jnz .Lfail_align

    movq 0(%rsp), %r12              /* r12 = argc */
    cmpq $1, %r12
    je .Lcheck_argv0
    cmpq $2, %r12
    jne .Lfail_argc

.Lcheck_argv0:
    /* Verify argv[0] == "/init" and argv[argc] == NULL. */
    movq 8(%rsp), %rdi
    leaq expected_argv0(%rip), %rsi
    call .Lstreq
    testl %eax, %eax
    jz .Lfail_argv0
    cmpq $0, 8(%rsp,%r12,8)
    jne .Lfail_argv_null

    /* Verify initialized .data and demand-zero cross-page .bss. */
    movabsq $0x1122334455667788, %rax
    cmpq data_magic(%rip), %rax
    jne .Lfail_data
    incq data_magic(%rip)
    cmpq $0, bss_buf(%rip)
    jne .Lfail_bss
    leaq bss_buf(%rip), %rbx
    cmpq $0, 4096(%rbx)
    jne .Lfail_bss
    movq $0x5a5a, 4096(%rbx)
    cmpq $0x5a5a, 4096(%rbx)
    jne .Lfail_bss

    cmpq $2, %r12
    je .Lread_fd0_mode

    /* Normal /init mode: envp[0] == NULL, write greeting to fd 1, exit(0). */
    cmpq $0, 24(%rsp)
    jne .Lfail_env
    movl $1, %edi
    leaq init_msg(%rip), %rsi
    movl $(init_msg_end - init_msg), %edx
    movl $__NR_write, %eax
    syscall
    cmpq $(init_msg_end - init_msg), %rax
    jne .Lfail_write_init
    xorl %edi, %edi
    jmp .Lexit

.Lread_fd0_mode:
    /* Verify argv[1] == "read-fd0", envp[0] == "MINUX=v4.5", envp[1] == NULL. */
    movq 16(%rsp), %rdi
    leaq expected_argv1(%rip), %rsi
    call .Lstreq
    testl %eax, %eax
    jz .Lfail_argv1
    movq 32(%rsp), %rdi
    leaq expected_env0(%rip), %rsi
    call .Lstreq
    testl %eax, %eax
    jz .Lfail_env
    cmpq $0, 40(%rsp)
    jne .Lfail_env

    /* Verify fdtable access checks and EFAULT without advancing file->pos. */
    movl $1, %edi
    leaq bss_buf(%rip), %rsi
    movl $1, %edx
    movl $__NR_read, %eax
    syscall
    cmpq $-EBADF, %rax
    jne .Lfail_rd_wronly

    xorl %edi, %edi
    leaq expected_input(%rip), %rsi
    movl $1, %edx
    movl $__NR_write, %eax
    syscall
    cmpq $-EBADF, %rax
    jne .Lfail_wr_rdonly

    movl $9, %edi
    leaq bss_buf(%rip), %rsi
    movl $1, %edx
    movl $__NR_read, %eax
    syscall
    cmpq $-EBADF, %rax
    jne .Lfail_rd_badfd

    movl $9, %edi
    leaq expected_input(%rip), %rsi
    movl $1, %edx
    movl $__NR_write, %eax
    syscall
    cmpq $-EBADF, %rax
    jne .Lfail_wr_badfd

    /* Zero-length read/write must succeed with 0. */
    xorl %edi, %edi
    leaq bss_buf(%rip), %rsi
    xorl %edx, %edx
    movl $__NR_read, %eax
    syscall
    testq %rax, %rax
    jnz .Lfail_zero_io

    movl $1, %edi
    leaq expected_input(%rip), %rsi
    xorl %edx, %edx
    movl $__NR_write, %eax
    syscall
    testq %rax, %rax
    jnz .Lfail_zero_io

    /* read(0) into read-only .rodata must return -EFAULT and preserve file->pos. */
    xorl %edi, %edi
    leaq expected_input(%rip), %rsi
    movl $1, %edx
    movl $__NR_read, %eax
    syscall
    cmpq $-EFAULT, %rax
    jne .Lfail_rd_rodata

    /* write(1) from unmapped user address or kernel address must return -EFAULT. */
    movl $1, %edi
    movabsq $0x00007f8000000000, %rsi
    movl $4, %edx
    movl $__NR_write, %eax
    syscall
    cmpq $-EFAULT, %rax
    jne .Lfail_wr_unmapped

    movl $1, %edi
    movabsq $0xffff800000000000, %rsi
    movl $4, %edx
    movl $__NR_write, %eax
    syscall
    cmpq $-EFAULT, %rax
    jne .Lfail_wr_kernel

    /* Read pre-opened initramfs file via read(0) in 7-byte chunks until EOF. */
    leaq bss_buf(%rip), %r13
    xorl %r14d, %r14d
.Lread_loop:
    xorl %edi, %edi
    leaq (%r13,%r14), %rsi
    movl $7, %edx
    movl $__NR_read, %eax
    syscall
    testq %rax, %rax
    js .Lfail_read_err
    jz .Lread_done
    addq %rax, %r14
    cmpq $256, %r14
    ja .Lfail_read_len
    jmp .Lread_loop

.Lread_done:
    cmpq $(expected_input_end - expected_input), %r14
    jne .Lfail_read_len

    leaq expected_input(%rip), %rsi
    xorl %ecx, %ecx
.Lcmp_loop:
    cmpq %r14, %rcx
    je .Lcmp_ok
    movzbl (%r13,%rcx), %eax
    movzbl (%rsi,%rcx), %edx
    cmpl %edx, %eax
    jne .Lfail_read_cmp
    incq %rcx
    jmp .Lcmp_loop

.Lcmp_ok:
    movl $1, %edi
    leaq read_prefix(%rip), %rsi
    movl $(read_prefix_end - read_prefix), %edx
    movl $__NR_write, %eax
    syscall
    cmpq $(read_prefix_end - read_prefix), %rax
    jne .Lfail_write_prefix

    movl $1, %edi
    movq %r13, %rsi
    movq %r14, %rdx
    movl $__NR_write, %eax
    syscall
    cmpq %r14, %rax
    jne .Lfail_write_echo

    movl $42, %edi
    jmp .Lexit

/* Compare NUL-terminated strings in RDI and RSI; return 1 if equal, 0 otherwise. */
.Lstreq:
    testq %rdi, %rdi
    jz .Lstreq_no
.Lstreq_loop:
    movzbl (%rdi), %eax
    movzbl (%rsi), %edx
    cmpl %edx, %eax
    jne .Lstreq_no
    testl %eax, %eax
    jz .Lstreq_yes
    incq %rdi
    incq %rsi
    jmp .Lstreq_loop
.Lstreq_yes:
    movl $1, %eax
    retq
.Lstreq_no:
    xorl %eax, %eax
    retq

.Lfail_align:        movl $1, %edi;  jmp .Lexit
.Lfail_argc:         movl $2, %edi;  jmp .Lexit
.Lfail_argv0:        movl $3, %edi;  jmp .Lexit
.Lfail_argv_null:    movl $4, %edi;  jmp .Lexit
.Lfail_data:         movl $5, %edi;  jmp .Lexit
.Lfail_bss:          movl $6, %edi;  jmp .Lexit
.Lfail_env:          movl $7, %edi;  jmp .Lexit
.Lfail_write_init:   movl $8, %edi;  jmp .Lexit
.Lfail_argv1:        movl $9, %edi;  jmp .Lexit
.Lfail_rd_wronly:    movl $11, %edi; jmp .Lexit
.Lfail_wr_rdonly:    movl $12, %edi; jmp .Lexit
.Lfail_rd_badfd:     movl $13, %edi; jmp .Lexit
.Lfail_wr_badfd:     movl $14, %edi; jmp .Lexit
.Lfail_zero_io:      movl $15, %edi; jmp .Lexit
.Lfail_rd_rodata:    movl $16, %edi; jmp .Lexit
.Lfail_wr_unmapped:  movl $17, %edi; jmp .Lexit
.Lfail_wr_kernel:    movl $18, %edi; jmp .Lexit
.Lfail_read_err:     movl $19, %edi; jmp .Lexit
.Lfail_read_len:     movl $20, %edi; jmp .Lexit
.Lfail_read_cmp:     movl $21, %edi; jmp .Lexit
.Lfail_write_prefix: movl $22, %edi; jmp .Lexit
.Lfail_write_echo:   movl $23, %edi; jmp .Lexit

.Lexit:
    movl $__NR_exit, %eax
    syscall
    ud2
.size _start, . - _start

.section .note.GNU-stack,"",@progbits
