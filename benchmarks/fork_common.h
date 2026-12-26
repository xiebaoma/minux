#ifndef FORK_COMMON_H
#define FORK_COMMON_H

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { BATCHES = 11, ROUNDS = 10 };

static void fail(const char *operation)
{
	perror(operation);
	exit(EXIT_FAILURE);
}

static long long now_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
		fail("clock_gettime");
	return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void wait_child(pid_t pid)
{
	int status;
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			fail("waitpid");
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		fprintf(stderr, "Child failed (wait status %#x)\n", status);
		exit(EXIT_FAILURE);
	}
}

static int compare_time(const void *a, const void *b)
{
	long long x = *(const long long *)a;
	long long y = *(const long long *)b;
	return (x > y) - (x < y);
}

/* Minux 的用户态 printf 支持整数格式。保留三位小数，包括负的测量差值。 */
static void print_micros(long long ns)
{
	unsigned long long magnitude = ns < 0 ? -ns : ns;
	char buf[32];

	snprintf(buf, sizeof(buf), "%s%llu.%03llu", ns < 0 ? "-" : "",
		 magnitude / 1000, magnitude % 1000);
	printf(" %13s", buf);
}

static long system_page_size(void)
{
#ifdef _SC_PAGESIZE
	long page_size = sysconf(_SC_PAGESIZE);
	if (page_size <= 0)
		fail("sysconf");
#else
	/* Minux 的 RV64 与 x86-64 用户页均为 4 KiB。 */
	long page_size = 4096;
#endif
	return page_size;
}

#endif
