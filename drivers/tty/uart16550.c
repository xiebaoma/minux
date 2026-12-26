#include <minux/tty.h>
#include <minux/uart16550.h>

#define UART_IER_RX    0x01
#define UART_IER_TX    0x02
#define UART_IIR_NONE  0x01
#define UART_IIR_ID    0x0e
#define UART_IIR_THRE  0x02
#define UART_IIR_RX    0x04
#define UART_IIR_TIMEOUT 0x0c
#define UART_IIR_FIFO  0xc0
#define UART_MCR_OUT2  0x08
#define UART_LSR_DR    0x01
#define UART_FIFO_SIZE 16

static void set_tx_irq(bool enabled)
{
	uart_write_reg(UART_IER, UART_IER_RX | (enabled ? UART_IER_TX : 0));
}

void uart16550_putc(u8 byte)
{
	while (!(uart_read_reg(UART_LSR) & UART_LSR_THRE))
		;
	uart_write_reg(UART_DATA, byte);
}

void uart16550_flush(void)
{
	for (unsigned int i = 0; i < 1000000U; i++) {
		if (uart_read_reg(UART_LSR) & UART_LSR_TEMT)
			return;
	}
}

void uart16550_enable_irqs(void)
{
	/* PC 上 OUT2 门控中断输出。初始只开 RX，首个写者打开 THRE。 */
	uart_write_reg(UART_MCR, uart_read_reg(UART_MCR) | UART_MCR_OUT2);
	tty_bind_output(set_tx_irq, uart16550_putc);
	set_tx_irq(false);
}

static void fill_fifo(u8 iir)
{
	u8 buf[UART_FIFO_SIZE];
	size_t capacity = (iir & UART_IIR_FIFO) == UART_IIR_FIFO ? sizeof(buf) : 1;
	size_t n = tty_tx_pull(buf, capacity);

	for (size_t i = 0; i < n; i++)
		uart_write_reg(UART_DATA, buf[i]);
}

void uart16550_interrupt(void)
{
	/* RX 和 TX 共用一条 IRQ。边沿触发时必须处理完所有挂起原因再 EOI。 */
	for (;;) {
		u8 iir = uart_read_reg(UART_IIR);
		if (iir & UART_IIR_NONE)
			return;
		switch (iir & UART_IIR_ID) {
		case UART_IIR_THRE:
			fill_fifo(iir);
			break;
		case UART_IIR_RX:
		case UART_IIR_TIMEOUT:
			while (uart_read_reg(UART_LSR) & UART_LSR_DR)
				tty_receive_char(uart_read_reg(UART_DATA));
			break;
		default:
			return;
		}
	}
}
