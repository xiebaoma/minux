.section .text.entry,"ax",@progbits
.globl _start
.type _start,@function
_start:
    movq %rsp, %rsi             # Preserve the loader's original stack top.
    call x86_64_boot_kernel
    ud2
.size _start, . - _start

.text
.globl x86_enter_high_half
.type x86_enter_high_half,@function
# rdi = boot info PA, rsi = stack top PA, rdx = loader CR3, rcx = VA offset.
x86_enter_high_half:
    leaq .Lhigh_entry(%rip), %rax
    addq %rcx, %rax
    jmp *%rax

.Lhigh_entry:
    # Discard the low-address call frames and enter C on the high stack.
    leaq (%rsi,%rcx), %rsp
    andq $-16, %rsp
    xorq %rbp, %rbp
    addq %rcx, %rdi
    movq %rdx, %rsi
    call x86_64_boot_high
    ud2
.size x86_enter_high_half, . - x86_enter_high_half

.section .note.GNU-stack,"",@progbits
