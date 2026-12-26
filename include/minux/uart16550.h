#ifndef _MINUX_UART16550_H
#define _MINUX_UART16550_H

#include <minux/types.h>

#define UART_DATA 0
#define UART_IER  1
#define UART_IIR  2
#define UART_FCR  2
#define UART_LCR  3
#define UART_MCR  4
#define UART_LSR  5

#define UART_LCR_DLAB  0x80
#define UART_LSR_THRE  0x20
#define UART_LSR_TEMT  0x40
#define UART_FCR_FIFO  0x01

/* 平台提供控制台 UART 的寄存器访问和中断路由。 */
u8 uart_read_reg(unsigned int reg);
void uart_write_reg(unsigned int reg, u8 value);
void uart16550_putc(u8 byte);
void uart16550_flush(void);
void uart16550_enable_irqs(void);
void uart16550_interrupt(void);

#endif
