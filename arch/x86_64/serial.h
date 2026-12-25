#ifndef MINUX_X86_64_SERIAL_H
#define MINUX_X86_64_SERIAL_H

#define X86_COM1_PORT 0x3f8
#define X86_COM1_IRQ 4
#define X86_COM1_CLOCK_HZ 1843200U
#define X86_UART_REGISTER_COUNT 8

struct x86_acpi_platform;

void x86_serial_init(void);
void x86_serial_write(const char *message);
void x86_com1_enable_irqs(const struct x86_acpi_platform *platform);
void x86_com1_interrupt(void);

#endif
