#include <errno.h>
#include <signal.h>
#include <unistd.h>

pid_t __real_fork(void);

pid_t __wrap_fork(void)
{
	static int calls;
	static pid_t first_child;
	int tty = isatty(STDIN_FILENO);

	calls++;
	if (tty && tcgetpgrp(STDIN_FILENO) != getpgrp())
		_exit(92);
	if (calls == 2) {
		if (!tty) {
			errno = ENOMEM;
			return -1;
		}
		/* 此时首段已入组，第二段还没创建。串口测试按 Ctrl-C 后用换行放行。 */
		static const char marker[] = "test: assembling foreground group\n";
		char newline;
		if (write(STDERR_FILENO, marker, sizeof(marker) - 1) != sizeof(marker) - 1 ||
		    read(STDIN_FILENO, &newline, 1) != 1 || newline != '\n')
			_exit(90);
	}
	if (calls == 3 && !tty) {
		/* 后续命令启动前，首段应已终止并被回收；僵尸仍能被 kill(pid, 0) 找到。 */
		if (kill(first_child, 0) != -1 || errno != ESRCH)
			_exit(91);
	}
	pid_t pid = __real_fork();
	if (calls == 1)
		first_child = pid;
	return pid;
}
