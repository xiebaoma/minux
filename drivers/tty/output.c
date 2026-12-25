#include <minux/console.h>
#include <minux/errno.h>
#include <minux/irq.h>
#include <minux/poll.h>
#include <minux/signal.h>
#include <minux/task.h>
#include <minux/tty.h>
#include <minux/uaccess.h>
#include <minux/wait.h>

#define TX_SIZE 2048
#define TX_RESERVE 128 /* 接收中断中的回显和终端恢复不能等空间。 */

/* 队列保存原字节，换行扩展在出队时完成，write 的计数不受影响。 */
static char output[TX_SIZE];
static size_t head, tail;
static bool sent_cr;
static struct wait_queue writers;
static void (*set_tx_irq)(bool);

/* 只在启动期、队列为空时绑定发送端。 */
void tty_bind_output(void (*enable)(bool))
{
	init_wait_queue(&writers);
	head = tail = 0;
	sent_cr = false;
	set_tx_irq = enable;
}

static bool has_room(void *arg)
{
	(void)arg;
	return tail - head < TX_SIZE - TX_RESERVE;
}

bool tty_writable(struct poll_table *table)
{
	if (set_tx_irq)
		poll_wait(table, &writers);
	return has_room(NULL);
}

/* 发布数据和启动发送在同一个关中断区间，避免空队列丢失唤醒。 */
static void publish(size_t n)
{
	if (!n)
		return;
	if (!set_tx_irq) {
		/* 启动自测早于 UART IRQ。同步消耗这一批，读写位置始终为 0。 */
		early_console_write(output, n);
		return;
	}
	bool idle = head == tail;
	tail += n;
	if (idle)
		set_tx_irq(true);
}

static bool try_queue(const char *buf, size_t len)
{
	if (len > TX_SIZE - (tail - head))
		return false;
	for (size_t i = 0; i < len; i++)
		output[(tail + i) % TX_SIZE] = buf[i];
	publish(len);
	return true;
}

void tty_echo(const char *buf, size_t len)
{
	/* 即使保留空间也已耗尽，接收中断仍须继续处理输入和信号。 */
	try_queue(buf, len);
}

/* 关机或重启前同步排空串口队列，避免已输出的字符停留在内存缓冲中。 */
void tty_flush_output(void)
{
	unsigned long irq = arch_local_irq_save();

	if (set_tx_irq)
		set_tx_irq(false);
	sent_cr = false;
	while (head != tail) {
		size_t pos = head % TX_SIZE;
		size_t chunk = tail - head;
		if (chunk > TX_SIZE - pos)
			chunk = TX_SIZE - pos;
		early_console_write(output + pos, chunk);
		head += chunk;
	}
	arch_local_irq_restore(irq);
}

/* 已排队的用户输出应先于随后的 exec/exit 日志。日志本身不得阻塞等待中断。 */
void console_write_log(const char *buf, size_t len, bool emergency)
{
	unsigned long irq = arch_local_irq_save();
	if (emergency || head == tail || !try_queue(buf, len))
		early_console_write(buf, len);
	arch_local_irq_restore(irq);
}

ssize_t tty_write(uintptr_t addr, size_t count, bool nonblock)
{
	unsigned long irq = arch_local_irq_save();
	size_t done = 0;
	int err = 0;

	while (done < count) {
		if (signal_has_pending(task_current())) {
			err = -EINTR;
			break;
		}
		if (!has_room(NULL)) {
			if (nonblock) {
				err = -EAGAIN;
				break;
			}
			err = wait_event_interruptible(&writers, has_room, NULL);
			if (err)
				break;
		}
		size_t pos = tail % TX_SIZE;
		size_t chunk = TX_SIZE - TX_RESERVE - (tail - head);
		if (chunk > TX_SIZE - pos)
			chunk = TX_SIZE - pos;
		if (chunk > count - done)
			chunk = count - done;
		size_t copied = chunk - copy_from_user(output + pos, addr + done, chunk);
		publish(copied);
		done += copied;
		if (copied != chunk) {
			err = -EFAULT;
			break;
		}
	}
	arch_local_irq_restore(irq);
	return done ? (ssize_t)done : err;
}

/* 驱动只在 FIFO 可写时取一批。CR 和 LF 可能恰好跨越两次中断。 */
size_t tty_tx_pull(u8 *buf, size_t capacity)
{
	bool full = !has_room(NULL);
	size_t n = 0;

	while (n < capacity && head != tail) {
		char ch = output[head % TX_SIZE];

		if (ch == '\n' && !sent_cr) {
			buf[n++] = '\r';
			sent_cr = true;
		} else {
			buf[n++] = ch;
			sent_cr = false;
			head++;
		}
	}
	if (head == tail)
		set_tx_irq(false);
	if (full && has_room(NULL))
		wake_up_all(&writers);
	return n;
}
