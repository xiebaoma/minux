#include <asm/page.h>
#include <asm/plic.h>
#include <asm/uart.h>
#include <minux/panic.h>
#include <minux/uart16550.h>

#define SIE_SEIE (1UL << 9)

static uintptr_t uart_base;
static u32 uart_irq;

u8 uart_read_reg(unsigned int offset)
{
	return *(volatile u8 *)(uart_base + offset);
}

void uart_write_reg(unsigned int offset, u8 value)
{
	*(volatile u8 *)(uart_base + offset) = value;
}

void uart_init(const struct hw_console_info *console)
{
	if (!console || console->type != HW_CONSOLE_NS16550 ||
	    console->regs.type != HW_RES_MMIO ||
	    console->irq.type != HW_RES_IRQ)
		panic("missing or unsupported ns16550 MMIO console in hwinfo");
	uart_base = (uintptr_t)arch_phys_to_virt(console->regs.start);
	uart_irq = (u32)console->irq.start;

	/* 保留 OpenSBI 设置的波特率，清 DLAB 后偏移 1 才是 IER。 */
	uart_write_reg(UART_LCR, uart_read_reg(UART_LCR) & ~UART_LCR_DLAB);
	uart_write_reg(UART_IER, 0);
	/* 开 FIFO，接收阈值为 1 字节；保留启动期间已收到的字符。 */
	uart_write_reg(UART_FCR, UART_FCR_FIFO);
	plic_enable_irq(uart_irq);
	uart16550_enable_irqs();
	asm volatile("fence iorw, iorw" : : : "memory");
	/* 设备和 PLIC 都已配置，最后才开放 S 模式外部中断。 */
	asm volatile("csrs sie, %0" : : "r"(SIE_SEIE) : "memory");
}

u32 uart_irq_number(void)
{
	return uart_irq;
}

void uart_handle_interrupt(void)
{
	uart16550_interrupt();
}
