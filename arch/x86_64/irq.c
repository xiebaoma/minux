#include <minux/irq.h>

#define RFLAGS_IF (1UL << 9)

unsigned long arch_local_irq_save(void)
{
    unsigned long flags;

    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    return flags & RFLAGS_IF;
}

void arch_local_irq_enable(void)
{
    __asm__ volatile("sti" : : : "memory");
}

void arch_local_irq_restore(unsigned long flags)
{
    if (flags & RFLAGS_IF)
        arch_local_irq_enable();
    else
        __asm__ volatile("cli" : : : "memory");
}

void arch_wait_for_interrupt(void)
{
    /* STI delays maskable interrupts until after HLT. Return with IF clear. */
    __asm__ volatile("sti; hlt; cli" : : : "memory");
}
