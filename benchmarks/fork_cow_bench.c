/* 用户态 fork、写时复制和进程回收测试，运行方法见 benchmarks/README.md。 */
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

static void run_child(volatile unsigned char *mem, size_t page_size, size_t writes)
{
	pid_t pid = fork();
	if (pid < 0)
		fail("fork");
	if (pid == 0) {
		for (size_t i = 0; i < writes; i++)
			mem[i * page_size] = 2;
		_exit(0);
	}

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

static void measure(size_t mib, size_t page_size, int fixed)
{
	size_t bytes = mib * 1024 * 1024;
	size_t pages = bytes / page_size;
	volatile unsigned char *mem = NULL;
	if (bytes) {
		mem = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (mem == MAP_FAILED)
			fail("mmap");
		/* 在计时前写入每页，确保子进程继承已有数据。 */
		for (size_t i = 0; i < pages; i++)
			mem[i * page_size] = 1;
	}

	/* 大映射额外测固定写入前 16 MiB 的情况，64 MiB 的 25% 已覆盖。 */
	const size_t dirty_pages[] = { 0, fixed ? 1024 : pages / 4, pages, 16 * 1024 * 1024 / page_size };
	int cases = pages ? 3 : 1;
	if (fixed)
		cases = 2;
	else if (mib > 64)
		cases++;
	long long samples[4][BATCHES];
	/* 第一批预热，随后轮换写入比例，减小固定顺序的影响。 */
	for (int batch = 0; batch <= BATCHES; batch++) {
		for (int j = 0; j < cases; j++) {
			int k = (batch + j) % cases;
			size_t writes = dirty_pages[k];
			long long start = now_ns();
			for (int n = 0; n < ROUNDS; n++)
				run_child(mem, page_size, writes);
			long long elapsed = now_ns() - start;
			if (batch > 0)
				samples[k][batch - 1] = elapsed;

			for (size_t i = 0; i < pages; i++) {
				if (mem[i * page_size] != 1) {
					fprintf(stderr, "Parent page %zu changed\n", i);
					exit(EXIT_FAILURE);
				}
			}
		}
	}
	if (bytes && munmap((void *)mem, bytes) < 0)
		fail("munmap");

	for (int k = 0; k < cases; k++) {
		qsort(samples[k], BATCHES, sizeof(samples[k][0]), compare_time);
		size_t writes = dirty_pages[k];
		long long median = samples[k][BATCHES / 2];
		size_t kib = writes * page_size / 1024;
		printf("%5zu %7zu %8zu %8zu", mib, pages, kib, writes);
		print_micros((median + ROUNDS / 2) / ROUNDS);
		if (writes)
			print_micros((median - samples[0][BATCHES / 2]) / (ROUNDS * (long long)writes));
		putchar('\n');
	}
	fflush(stdout);
}

int main(int argc, char **argv)
{
	int fixed = argc == 2 && strcmp(argv[1], "--fixed") == 0;
	if (argc > 2 || (argc == 2 && !fixed && strcmp(argv[1], "--large") != 0)) {
		fprintf(stderr, "Usage: %s [--large | --fixed]\n", argv[0]);
		return EXIT_FAILURE;
	}
#ifdef _SC_PAGESIZE
	long page_size = sysconf(_SC_PAGESIZE);
	if (page_size <= 0)
		fail("sysconf");
#else
	/* Minux 的 RV64 与 x86-64 用户页均为 4 KiB。 */
	long page_size = 4096;
#endif
	printf("Page size: %ld bytes. Median of %d batches, %d fork/wait cycles each.\n",
	       page_size, BATCHES, ROUNDS);
	puts("  MiB   pages  COW_KiB  written     median_us extra_us/page");
	if (!fixed) {
		measure(0, page_size, 0);
		measure(1, page_size, 0);
		measure(4, page_size, 0);
	}
	measure(16, page_size, fixed);
	if (argc == 2) {
		measure(64, page_size, fixed);
		measure(256, page_size, fixed);
		measure(1024, page_size, fixed);
	}
	return 0;
}
