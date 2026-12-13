.text
.globl x86_enter_kernel
.globl x86_enter_kernel_end

# UEFI x64 ABI: rcx = CR3, rdx = entry, r8 = stack top, r9 = boot info.
x86_enter_kernel:
    cli
    cld
    movq %cr4, %rax
    andq $~(1 << 7), %rax       # Drop firmware global TLB entries.
    movq %rax, %cr4
    movq %rcx, %cr3
    movq %r8, %rsp
    xorq %rbp, %rbp
    movq %r9, %rdi             # SysV x86-64 first argument.
    jmp *%rdx
x86_enter_kernel_end:
