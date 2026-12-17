#ifndef MINUX_X86_64_IOAPIC_H
#define MINUX_X86_64_IOAPIC_H

#include <stdint.h>

/* Mask all firmware routes and return the number of redirection entries. */
unsigned int x86_ioapic_mask_all(volatile void *mmio);
void x86_ioapic_route(volatile void *mmio, unsigned int pin, uint32_t apic_id,
                      uint8_t vector, uint32_t irq_flags);

#endif
