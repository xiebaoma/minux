/*
 * printk：内核的 printf。对照 Linux 的 kernel/printk/printk.c。
 *
 * 当前为简化实现：
 *   - 支持 KERN_EMERG ~ KERN_DEBUG 日志级别
 *   - 支持 console_loglevel 过滤
 *   - 使用 vsnprintf 格式化字符串
 *   - 普通日志与 TTY 输出保持顺序，紧急日志直接使用早期控制台
 *   - 使用栈上缓冲区，避免静态缓冲区的重入问题
 *
 * 暂不支持：
 *   - 环形日志缓冲区
 *   - 多控制台注册
 *   - 并发输出保护
 *   - 日志时间戳
 */

#include <minux/printk.h>
#include <minux/sprintf.h>
#include <minux/console.h>
#include <minux/stdarg.h>

int console_loglevel = CONSOLE_LOGLEVEL_DEFAULT;
#define PRINTK_BUF_SIZE 512

/*
 * printk - 格式化并输出内核日志
 * @fmt: 格式字符串，可以包含 KERN_* 日志级别前缀
 * @...: 格式化参数
 *
 * 返回值：
 *   > 0：实际输出的字符数
 *   = 0：消息被过滤，或者没有字符输出
 *   < 0：格式化失败
 */
int printk(const char *fmt, ...)
{
	char buf[PRINTK_BUF_SIZE];
	va_list args;
	int level;
	int ret;
	size_t len;

	level = printk_get_level(fmt);
	if (level)
		level -= '0';
	else
		level = MESSAGE_LOGLEVEL_DEFAULT;
	if (level >= console_loglevel)
		return 0;

	fmt = printk_skip_level(fmt);
	va_start(args, fmt);
	ret = vsnprintf(buf, sizeof(buf), fmt, args);
	va_end(args);
	if (ret <= 0)
		return ret;

	len = (size_t)ret;
	if (len >= sizeof(buf))
		len = sizeof(buf) - 1;

	console_write_log(buf, len, level == 0);

	return (int)len;
}
