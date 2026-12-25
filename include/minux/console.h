#ifndef _MINUX_CONSOLE_H
#define _MINUX_CONSOLE_H

#include <minux/types.h>

struct stream_operations;
const struct stream_operations *console_get_operations(void);
void console_write_log(const char *s, size_t n, bool emergency);
void early_console_write(const char *s, size_t n);

#endif
