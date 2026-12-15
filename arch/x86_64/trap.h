#ifndef MINUX_X86_64_TRAP_H
#define MINUX_X86_64_TRAP_H

#define X86_KERNEL_CS 0x08
#define X86_KERNEL_DS 0x10
#define X86_EXCEPTION_COUNT 32
#define X86_IDT_COUNT 256
#define X86_VECTOR_PAGE_FAULT 14
#define X86_VECTOR_LAPIC_TIMER 0x20
#define X86_VECTOR_LAPIC_SPURIOUS 0xff

#ifndef __ASSEMBLER__
#include <stdint.h>

/* The entry stubs place the vector and an error code before the saved RIP. */
struct x86_exception_frame {
    uint64_t vector;
    uint64_t error_code;
    uint64_t rip;
};

void x86_trap_init(void);
_Noreturn void x86_exception_handler(const struct x86_exception_frame *frame, uint64_t cr2);
#endif

#endif
