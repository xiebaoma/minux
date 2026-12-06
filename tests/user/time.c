#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define REQUIRE(expr) do { if (!(expr)) _exit(__LINE__); } while (0)

static uint64_t clock_ns(void)
{
	struct timespec ts;

	REQUIRE(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
	REQUIRE(ts.tv_sec >= 0 && ts.tv_nsec >= 0 && ts.tv_nsec < 1000000000L);
	return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static void test_clock_and_sleep(void)
{
	const struct timespec delay = { .tv_nsec = 15000001 };
	const struct timespec zero = { 0 };
	struct timespec bad, rem = { .tv_sec = -1, .tv_nsec = -1 };
	uint64_t last = clock_ns();

	for (int i = 0; i < 16; i++) {
		uint64_t now = clock_ns();

		REQUIRE(now >= last);
		last = now;
	}
	REQUIRE(nanosleep(&delay, &rem) == 0 && rem.tv_sec == -1 && rem.tv_nsec == -1);
	REQUIRE(clock_ns() - last >= (uint64_t)delay.tv_nsec);
	REQUIRE(nanosleep(&zero, NULL) == 0);

	REQUIRE(clock_gettime(-1, &rem) == -1 && errno == EINVAL);
	REQUIRE(clock_gettime(CLOCK_MONOTONIC, NULL) == -1 && errno == EFAULT);
	REQUIRE(nanosleep(NULL, &rem) == -1 && errno == EFAULT);
	bad = (struct timespec){ .tv_nsec = 1000000000L };
	REQUIRE(nanosleep(&bad, NULL) == -1 && errno == EINVAL);
	bad = (struct timespec){ .tv_nsec = -1 };
	REQUIRE(nanosleep(&bad, NULL) == -1 && errno == EINVAL);
	bad = (struct timespec){ .tv_sec = -1 };
	REQUIRE(nanosleep(&bad, NULL) == -1 && errno == EINVAL);
}

static void test_signal_and_reap(void)
{
	const struct timespec delay = { .tv_nsec = 15000000 };
	int fds[2], status;
	char ready;
	pid_t child;

	REQUIRE(pipe(fds) == 0);
	child = fork();
	REQUIRE(child >= 0);
	if (!child) {
		const struct timespec long_sleep = { .tv_sec = 5 };
		struct timespec rem;

		close(fds[0]);
		REQUIRE(write(fds[1], "R", 1) == 1);
		close(fds[1]);
		nanosleep(&long_sleep, &rem);
		_exit(1);
	}
	close(fds[1]);
	REQUIRE(read(fds[0], &ready, 1) == 1 && ready == 'R');
	close(fds[0]);
	REQUIRE(nanosleep(&delay, NULL) == 0);
	REQUIRE(waitpid(child, &status, WNOHANG) == 0);
	REQUIRE(kill(child, SIGTERM) == 0);
	REQUIRE(waitpid(child, &status, 0) == child);
	REQUIRE(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
	REQUIRE(waitpid(child, &status, WNOHANG) == -1 && errno == ECHILD);
}

int main(void)
{
	test_clock_and_sleep();
	test_signal_and_reap();
	return 0;
}
