#include <minux/hwinfo.h>
#include "ioapic.h"

#define IOAPIC_VERSION 0x01
#define IOAPIC_REDIRECTION 0x10
#define IOAPIC_ACTIVE_LOW (1U << 13)
#define IOAPIC_LEVEL (1U << 15)
#define IOAPIC_MASKED (1U << 16)
#define IOAPIC_MAX_PINS ((0x100 - IOAPIC_REDIRECTION) / 2)

static uint32_t ioapic_read(volatile uint32_t *regs, unsigned int reg)
{
    regs[0] = reg;
    return regs[4];
}

static void ioapic_write(volatile uint32_t *regs, unsigned int reg, uint32_t value)
{
    regs[0] = reg;
    regs[4] = value;
}

unsigned int x86_ioapic_mask_all(volatile void *mmio)
{
    unsigned int count = ((ioapic_read(mmio, IOAPIC_VERSION) >> 16) & 0xff) + 1;

    if (count > IOAPIC_MAX_PINS)
        return 0;
    for (unsigned int pin = 0; pin < count; pin++) {
        unsigned int low = IOAPIC_REDIRECTION + pin * 2;

        ioapic_write(mmio, low, ioapic_read(mmio, low) | IOAPIC_MASKED);
    }
    return count;
}

void x86_ioapic_route(volatile void *mmio, unsigned int pin, uint32_t apic_id,
                      uint8_t vector, uint32_t irq_flags)
{
    unsigned int low = IOAPIC_REDIRECTION + pin * 2;
    uint32_t entry = vector;

    if (irq_flags & HW_IRQ_FLAG_ACTIVE_LO)
        entry |= IOAPIC_ACTIVE_LOW;
    if (irq_flags & HW_IRQ_FLAG_LEVEL)
        entry |= IOAPIC_LEVEL;

    /* Program a fixed interrupt to the boot CPU with the entry masked. */
    ioapic_write(mmio, low, entry | IOAPIC_MASKED);
    ioapic_write(mmio, low + 1, apic_id << 24);
    ioapic_write(mmio, low, entry);
}
