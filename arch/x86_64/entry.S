.section .text.entry,"ax",@progbits
.globl _start
.type _start,@function
_start:
    call x86_64_kernel_main
.size _start, . - _start
.section .note.GNU-stack,"",@progbits
han