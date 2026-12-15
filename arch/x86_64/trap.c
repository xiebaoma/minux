#include "trap.h"

#define IDT_INTERRUPT_GATE 0x8e /* Present, DPL 0, 64-bit interrupt gate. */

struct x86_descriptor_pointer {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

struct x86_idt_gate {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t ist;
    uint8_t attributes;
    uint16_t offset_middle;
    uint32_t offset_high;
    uint32_t reserved;
};

_Static_assert(sizeof(struct x86_descriptor_pointer) == 10, "x86 GDTR/IDTR size");
_Static_assert(sizeof(struct x86_idt_gate) == 16, "x86-64 IDT gate size");

/* Set the accessed bits up front so the CPU can use a read-only GDT. */
static const uint64_t gdt[] = {
    [0] = 0,
    [X86_KERNEL_CS / 8] = UINT64_C(0x00af9b000000ffff),
    [X86_KERNEL_DS / 8] = UINT64_C(0x00cf93000000ffff),
};
_Alignas(16) static struct x86_idt_gate idt[X86_IDT_COUNT];

extern const int32_t x86_exception_offsets[X86_EXCEPTION_COUNT];
void x86_load_gdt(const struct x86_descriptor_pointer *gdtr);
void x86_timer_irq_entry(void) __attribute__((visibility("hidden")));
void x86_spurious_irq_entry(void) __attribute__((visibility("hidden")));

static void set_interrupt_gate(unsigned int vector, uintptr_t handler)
{
    idt[vector] = (struct x86_idt_gate){
        .offset_low = (uint16_t)handler,
        .selector = X86_KERNEL_CS,
        .attributes = IDT_INTERRUPT_GATE,
        .offset_middle = (uint16_t)(handler >> 16),
        .offset_high = (uint32_t)(handler >> 32),
    };
}

void x86_trap_init(void)
{
    struct x86_descriptor_pointer gdtr, idtr;

    /* Store the bases at run time, after the loader has chosen the load address. */
    gdtr.limit = sizeof(gdt) - 1;
    gdtr.base = (uintptr_t)gdt;
    idtr.limit = sizeof(idt) - 1;
    idtr.base = (uintptr_t)idt;

    for (unsigned int vector = 0; vector < X86_EXCEPTION_COUNT; vector++) {
        /* The signed offsets keep the exception table free of ELF relocations. */
        uintptr_t handler = (uintptr_t)x86_exception_offsets + x86_exception_offsets[vector];

        set_interrupt_gate(vector, handler);
    }
    set_interrupt_gate(X86_VECTOR_LAPIC_TIMER, (uintptr_t)x86_timer_irq_entry);
    set_interrupt_gate(X86_VECTOR_LAPIC_SPURIOUS, (uintptr_t)x86_spurious_irq_entry);

    x86_load_gdt(&gdtr);
    __asm__ volatile("lidt %0" : : "m"(idtr) : "memory");
}
