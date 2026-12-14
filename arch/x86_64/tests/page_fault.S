.text
.globl x86_page_fault_probe
.type x86_page_fault_probe,@function
x86_page_fault_probe:
    movb $0, (%rdi)
    retq
.size x86_page_fault_probe, . - x86_page_fault_probe

.section .note.GNU-stack,"",@progbits
