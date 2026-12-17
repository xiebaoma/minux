#include <minux/console.h>
#include <minux/page.h>
#include <minux/printk.h>
#include "acpi.h"
#include "cpu.h"
#include "ioapic.h"
#include "serial.h"
#include "timer.h"
#include "trap.h"

#define UART_DATA 0
#define UART_INTERRUPT_ENABLE 1
#define UART_FIFO_CONTROL 2
#define UART_LINE_CONTROL 3
#define UART_MODEM_CONTROL 4
#define UART_LINE_STATUS 5
#define UART_DLAB 0x80
#define UART_8N1 0x03
#define UART_RX_READY 0x01
#define UART_TX_EMPTY 0x20
#define UART_IER_RX 0x01
#define UART_MCR_OUT2 0x08

void x86_serial_init(void)
{
    x86_outb(X86_COM1_PORT + UART_LINE_CONTROL, UART_8N1);
    x86_outb(X86_COM1_PORT + UART_INTERRUPT_ENABLE, 0);
    x86_outb(X86_COM1_PORT + UART_LINE_CONTROL, UART_DLAB);
    x86_outb(X86_COM1_PORT + UART_DATA, 1); /* 115200 baud. */
    x86_outb(X86_COM1_PORT + UART_INTERRUPT_ENABLE, 0);
    x86_outb(X86_COM1_PORT + UART_LINE_CONTROL, UART_8N1);
    x86_outb(X86_COM1_PORT + UART_FIFO_CONTROL, 0x07); /* Enable and clear FIFOs. */
    x86_outb(X86_COM1_PORT + UART_MODEM_CONTROL, 0x03); /* DTR and RTS. */
}

static void serial_putc(char byte)
{
    while (!(x86_inb(X86_COM1_PORT + UART_LINE_STATUS) & UART_TX_EMPTY))
        __asm__ volatile("pause");
    x86_outb(X86_COM1_PORT + UART_DATA, (uint8_t)byte);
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

void x86_com1_enable_rx(const struct x86_acpi_platform *platform)
{
    volatile void *ioapic = arch_phys_to_virt(platform->com1_ioapic_base);

    x86_ioapic_route(ioapic, platform->com1_pin, platform->apic_id,
                     X86_VECTOR_COM1, platform->com1_irq_flags);
    /* OUT2 gates the UART's IRQ on PC hardware. Enable only receive interrupts. */
    x86_outb(X86_COM1_PORT + UART_MODEM_CONTROL,
             x86_inb(X86_COM1_PORT + UART_MODEM_CONTROL) | UART_MCR_OUT2);
    x86_outb(X86_COM1_PORT + UART_INTERRUPT_ENABLE, UART_IER_RX);
    pr_info("Minux: COM1 IRQ %u -> GSI %u, I/O APIC pin %u, vector 0x%x\n",
            X86_COM1_IRQ, platform->com1_gsi, platform->com1_pin, X86_VECTOR_COM1);
}

void x86_com1_interrupt(void)
{
    while (x86_inb(X86_COM1_PORT + UART_LINE_STATUS) & UART_RX_READY)
        tty_receive_char(x86_inb(X86_COM1_PORT + UART_DATA));
    x86_lapic_eoi();
}
