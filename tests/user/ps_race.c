#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static pid_t target;
static char target_path[sizeof("2147483647/stat")];
static char later_path[sizeof("2147483647/stat")];
static int saw_missing_target, saw_later_pid;

int __real_main(int argc, char *argv[]);
int __real_openat(int dirfd, const char *path, int flags, ...);

int __wrap_openat(int dirfd, const char *path, int flags, ...)
{
	int is_target = !strcmp(path, target_path);

	/* ps 已经从 readdir 取到 PID，打开 stat 前让其真正被父进程回收。 */
	if (is_target && waitpid(target, NULL, 0) != target)
		return -1;
	int fd = __real_openat(dirfd, path, flags);

	if (is_target)
		saw_missing_target = fd < 0 && errno == ENOENT;
	else if (saw_missing_target && fd >= 0 && !strcmp(path, later_path))
		saw_later_pid = 1;
	return fd;
}

static pid_t fork_exiting_child(void)
{
	pid_t pid = fork();

	if (!pid)
		_exit(0);
	return pid;
}

int __wrap_main(int argc, char *argv[])
{
	target = fork_exiting_child();
	if (target < 0)
		return 1;
	pid_t later = fork_exiting_child();

	if (later < 0) {
		waitpid(target, NULL, 0);
		return 1;
	}
	snprintf(target_path, sizeof(target_path), "%d/stat", target);
	snprintf(later_path, sizeof(later_path), "%d/stat", later);
	int status = __real_main(argc, argv);

	if (!saw_missing_target)
		waitpid(target, NULL, 0);
	if (waitpid(later, NULL, 0) != later || !saw_later_pid) {
		fprintf(stderr, "ps-race: did not continue listing after PID %d disappeared\n", target);
		return 1;
	}
	return status;
}
