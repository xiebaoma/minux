#ifndef _MINUX_TTY_H
#define _MINUX_TTY_H

#include <minux/types.h>

struct poll_table;
struct task_struct;

/* /dev/console 是当前唯一的 TTY。 */
void tty_init(void);
ssize_t tty_read(uintptr_t addr, size_t count, bool nonblock);
ssize_t tty_write(uintptr_t addr, size_t count, bool nonblock);
bool tty_readable(struct poll_table *table);
bool tty_writable(struct poll_table *table);
void tty_set_fg_pgrp(int pgid);
int tty_get_fg_pgrp(void);
unsigned int tty_get_mode(void);
int tty_set_mode(unsigned int mode);
void tty_task_exit(struct task_struct *task);

/*
 * 串口驱动在关本地中断时调用。发送队列从空变为非空时开启 TX 中断。
 * 同步发送端直接写出 tty_tx_pull 已转换的字节。
 */
void tty_bind_output(void (*set_tx_irq)(bool), void (*put_byte)(u8));
void tty_receive_char(u8 ch);
size_t tty_tx_pull(u8 *buf, size_t capacity);
void tty_echo(const char *buf, size_t len);
void tty_flush_output(void);

#endif
