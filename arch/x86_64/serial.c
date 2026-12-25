#include <minux/console.h>
#include <minux/printk.h>
#include <minux/uart16550.h>
#include "acpi.h"
#include "cpu.h"
#include "ioapic.h"
#include "serial.h"
#include "timer.h"
#include "trap.h"

#define UART_8N1 0x03

u8 uart_read_reg(unsigned int reg)
{
    return x86_inb(X86_COM1_PORT + reg);
}

void uart_write_reg(unsigned int reg, u8 value)
{
    x86_outb(X86_COM1_PORT + reg, value);
}

void x86_serial_init(void)
{
    uart_write_reg(UART_LCR, UART_8N1);
    uart_write_reg(UART_IER, 0);
    uart_write_reg(UART_LCR, UART_LCR_DLAB);
    uart_write_reg(UART_DATA, 1); /* 115200 baud. */
    uart_write_reg(UART_IER, 0);
    uart_write_reg(UART_LCR, UART_8N1);
    uart_write_reg(UART_FCR, 0x07); /* Enable and clear FIFOs. */
    uart_write_reg(UART_MCR, 0x03); /* DTR and RTS. */
}

static void serial_putc(char byte)
{
    while (!(uart_read_reg(UART_LSR) & UART_LSR_THRE))
        __asm__ volatile("pause");
    uart_write_reg(UART_DATA, (uint8_t)byte);
}

void x86_serial_write(const char *message)
{
    while (*message)
        serial_putc(*message++);
}

void early_console_write(const char *message, size_t size)
{
    while (size--) {
        if (*message == '\n')
            serial_putc('\r');
        serial_putc(*message++);
    }
}

void x86_com1_enable_irqs(const struct x86_acpi_platform *platform)
{
    x86_ioapic_route(platform->com1_ioapic, platform->com1_pin, platform->apic_id,
                     X86_VECTOR_COM1, platform->com1_irq_flags);
    uart16550_enable_irqs();
    pr_info("Minux: COM1 IRQ %u -> GSI %u, I/O APIC pin %u, vector 0x%x\n",
            X86_COM1_IRQ, platform->com1_gsi, platform->com1_pin, X86_VECTOR_COM1);
}

void x86_com1_interrupt(void)
{
    uart16550_interrupt();
    x86_lapic_eoi();
}
