#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define REQUIRE(expr) do { \
	if (!(expr)) { \
		int tty = open("/dev/console", O_WRONLY); \
		if (tty >= 0) \
			dprintf(tty, "ppoll fail line %d errno=%d\n", __LINE__, errno); \
		_exit(__LINE__); \
	} \
} while (0)

static const struct timespec zero;
static const struct timespec short_wait = { .tv_nsec = 5000000 };
static char pipe_buf[PIPE_BUF];

static uint64_t clock_ns(void)
{
	struct timespec now;

	REQUIRE(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
	return (uint64_t)now.tv_sec * 1000000000ULL + now.tv_nsec;
}

static void test_pipe_events(void)
{
	int p[2];
	char byte;

	REQUIRE(pipe2(p, O_NONBLOCK) == 0);
	struct pollfd fds[] = {
		{ .fd = p[0], .events = POLLIN, .revents = -1 },
		{ .fd = p[1], .events = POLLOUT },
		{ .fd = -1, .events = POLLIN, .revents = -1 },
		{ .fd = INT_MAX },
	};

	REQUIRE(ppoll(fds, 4, &zero, NULL) == 2);
	REQUIRE(fds[0].revents == 0 && fds[1].revents == POLLOUT &&
		fds[2].revents == 0 && fds[3].revents == POLLNVAL);
	REQUIRE(write(p[1], pipe_buf, sizeof(pipe_buf)) == sizeof(pipe_buf));
	REQUIRE(ppoll(fds, 2, &zero, NULL) == 1);
	REQUIRE(fds[0].revents == POLLIN && fds[1].revents == 0);
	REQUIRE(read(p[0], &byte, 1) == 1 && ppoll(fds, 2, &zero, NULL) == 2);
	REQUIRE(fds[0].revents == POLLIN && fds[1].revents == POLLOUT);
	REQUIRE(close(p[1]) == 0);
	REQUIRE(ppoll(fds, 2, &zero, NULL) == 2);
	REQUIRE(fds[0].revents == (POLLIN | POLLHUP) && fds[1].revents == POLLNVAL);
	REQUIRE(read(p[0], pipe_buf, sizeof(pipe_buf)) == sizeof(pipe_buf) - 1);
	fds[0].events = 0;
	REQUIRE(ppoll(fds, 1, &zero, NULL) == 1 && fds[0].revents == POLLHUP);
	REQUIRE(close(p[0]) == 0);

	REQUIRE(pipe(p) == 0 && close(p[0]) == 0);
	fds[0] = (struct pollfd){ .fd = p[1] };
	REQUIRE(ppoll(fds, 1, &zero, NULL) == 1 && fds[0].revents == POLLERR);
	REQUIRE(close(p[1]) == 0);
}

static void test_multiple_waits(void)
{
	int a[2], b[2], handoff[2], status;
	char byte;

	REQUIRE(pipe(a) == 0 && pipe(b) == 0 && pipe(handoff) == 0);
	REQUIRE(write(a[1], pipe_buf, sizeof(pipe_buf)) == sizeof(pipe_buf));
	struct pollfd fds[] = {
		{ .fd = a[1], .events = POLLOUT },
		{ .fd = b[0], .events = POLLIN },
		{ .fd = b[0], .events = POLLIN },
	};

	pid_t pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		REQUIRE(nanosleep(&short_wait, NULL) == 0);
		REQUIRE(write(b[1], "B", 1) == 1);
		REQUIRE(read(handoff[0], &byte, 1) == 1);
		REQUIRE(nanosleep(&short_wait, NULL) == 0);
		REQUIRE(read(a[0], &byte, 1) == 1);
		_exit(0);
	}
	REQUIRE(ppoll(fds, 3, NULL, NULL) == 2);
	REQUIRE(fds[0].revents == 0 && fds[1].revents == POLLIN && fds[2].revents == POLLIN);
	REQUIRE(read(b[0], &byte, 1) == 1 && byte == 'B');
	REQUIRE(write(handoff[1], "R", 1) == 1);
	REQUIRE(ppoll(fds, 3, NULL, NULL) == 1);
	REQUIRE(fds[0].revents == POLLOUT && fds[1].revents == 0 && fds[2].revents == 0);
	REQUIRE(waitpid(pid, &status, 0) == pid && status == 0);
	REQUIRE(close(a[0]) == 0 && close(a[1]) == 0 && close(b[0]) == 0 && close(b[1]) == 0);
	REQUIRE(close(handoff[0]) == 0 && close(handoff[1]) == 0);
}

static void test_timeout_and_errors(void)
{
	static const struct pollfd read_only = { .fd = 0, .events = POLLIN };
	const struct timespec invalid = { .tv_nsec = 1000000000L };
	struct timespec timeout = short_wait;
	int p[2];

	REQUIRE(ppoll(NULL, 65, &zero, NULL) == -1 && errno == EINVAL);
	REQUIRE(ppoll(NULL, 1, &zero, NULL) == -1 && errno == EFAULT);
	REQUIRE(ppoll(NULL, 0, &invalid, NULL) == -1 && errno == EINVAL);
	REQUIRE(pipe(p) == 0 && p[0] == 0);
	struct pollfd fd = { .fd = p[0], .events = POLLIN };

	for (int i = 0; i < 3; i++) {
		uint64_t start = clock_ns();

		fd.revents = -1;
		REQUIRE(ppoll(&fd, 1, &timeout, NULL) == 0 && fd.revents == 0);
		REQUIRE(clock_ns() - start >= (uint64_t)short_wait.tv_nsec);
		REQUIRE(timeout.tv_sec == 0 && timeout.tv_nsec == short_wait.tv_nsec);
	}
	REQUIRE(ppoll((struct pollfd *)&read_only, 1, &short_wait, NULL) == -1 && errno == EFAULT);
	/* 失败后再次发布事件，也会触及之前登记过的队列。 */
	REQUIRE(write(p[1], "x", 1) == 1);
	REQUIRE(ppoll(&fd, 1, &zero, NULL) == 1 && fd.revents == POLLIN);
	REQUIRE(close(p[0]) == 0 && close(p[1]) == 0);
}

static void test_signal_mask(void)
{
	sigset_t blocked, current, empty;
	int p[2], handoff[2], status;
	char byte;

	REQUIRE(sigemptyset(&blocked) == 0 && sigaddset(&blocked, SIGTERM) == 0);
	REQUIRE(sigemptyset(&empty) == 0 && sigprocmask(SIG_SETMASK, &blocked, NULL) == 0);
	REQUIRE(ppoll(NULL, 0, &short_wait, &empty) == 0);
	REQUIRE(sigprocmask(SIG_SETMASK, NULL, &current) == 0 && current == blocked);
	REQUIRE(pipe(p) == 0 && pipe(handoff) == 0);
	pid_t pid = fork();

	REQUIRE(pid >= 0);
	if (!pid) {
		struct pollfd fd = { .fd = p[0], .events = POLLIN };

		REQUIRE(write(handoff[1], "R", 1) == 1);
		ppoll(&fd, 1, NULL, &empty);
		_exit(1);
	}
	REQUIRE(read(handoff[0], &byte, 1) == 1 && byte == 'R');
	REQUIRE(nanosleep(&short_wait, NULL) == 0);
	REQUIRE(kill(pid, SIGTERM) == 0);
	REQUIRE(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
	/* 中断返回后唤醒同一个管道队列，检查旧登记项已经移除。 */
	REQUIRE(write(p[1], "x", 1) == 1 && read(p[0], &byte, 1) == 1 && byte == 'x');
	REQUIRE(close(p[0]) == 0 && close(p[1]) == 0);
	REQUIRE(close(handoff[0]) == 0 && close(handoff[1]) == 0);
	REQUIRE(sigprocmask(SIG_SETMASK, &empty, NULL) == 0);
}

static void test_tty(void)
{
	struct pollfd fd = { .fd = open("/dev/console", O_RDONLY | O_NONBLOCK), .events = POLLIN };
	char buf[16];

	REQUIRE(fd.fd >= 0);
	REQUIRE(ppoll(&fd, 1, &zero, NULL) == 0);
	REQUIRE(write_all(STDOUT_FILENO, "ppoll tty waiting\n", sizeof("ppoll tty waiting\n") - 1) == 0);
	REQUIRE(ppoll(&fd, 1, NULL, NULL) == 1 && fd.revents == POLLIN);
	REQUIRE(read(fd.fd, buf, sizeof(buf)) == 10 && !memcmp(buf, "tty-ready\n", 10));
	REQUIRE(close(fd.fd) == 0);
	REQUIRE(write_all(STDOUT_FILENO, "ppoll tty woke\n", sizeof("ppoll tty woke\n") - 1) == 0);
}

int main(int argc, char *argv[])
{
	if (argc == 2 && !strcmp(argv[1], "tty")) {
		test_tty();
		return 0;
	}

	/* The pipe timeout case deliberately uses fd 0, including when launched with stdin. */
	close(STDIN_FILENO);
	test_pipe_events();
	test_multiple_waits();
	test_timeout_and_errors();
	test_signal_mask();
	return 0;
}
