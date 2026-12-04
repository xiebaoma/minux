#include <stdlib.h>
#include <unistd.h>

_Noreturn void exit(int status)
{
	/* 标准流无缓冲，内核负责关闭进程的文件描述符。 */
	_exit(status);
}
