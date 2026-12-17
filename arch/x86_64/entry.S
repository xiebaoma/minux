.section .text.entry,"ax",@progbits
.globl _start
.type _start,@function
_start:
    call x86_64_boot_kernel
.size _start, . - _start
.section .note.GNU-stack,"",@progbits
