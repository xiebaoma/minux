/* QEMU virt 的 ns16550a 串口，消费统一 hw_console_info 描述。 */
#ifndef _ASM_RISCV_UART_H
#define _ASM_RISCV_UART_H

#include <minux/hwinfo.h>

void uart_init(const struct hw_console_info *console);
u32 uart_irq_number(void);
void uart_handle_interrupt(void);

#endif /* _ASM_RISCV_UART_H */
