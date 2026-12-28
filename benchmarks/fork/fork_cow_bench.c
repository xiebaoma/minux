/* 用户态 fork、写时复制和进程回收测试，运行方法见 benchmarks/fork/README.md。 */
#include "fork_common.h"
#include <sys/resource.h>

#ifdef MINUX_RUSAGE_BASE
static void print_phase(const char *phase, pid_t pid, const struct minux_mm_usage *before,
			const struct minux_mm_usage *after)
{
	printf("fork_mm %s %d %lu %lu %lu %lu %lu %lu\n", phase, pid,
	       after->elapsed_ns - before->elapsed_ns,
	       after->leaf_slots - before->leaf_slots,
	       after->present_visits - before->present_visits,
	       after->tables - before->tables,
	       after->refs - before->refs,
	       after->writable - before->writable);
}

/* 每轮只回收一个直接退出的子进程，前后累计值之差就是这一轮的开销。 */
static void collect_child(pid_t pid)
{
	struct rusage before, after;

	if (getrusage(RUSAGE_CHILDREN, &before) < 0)
		fail("getrusage");
	wait_child(pid);
	if (getrusage(RUSAGE_CHILDREN, &after) < 0)
		fail("getrusage");
	print_phase("dup", pid, &before.ru_mm_dup, &after.ru_mm_dup);
	print_phase("destroy", pid, &before.ru_mm_destroy, &after.ru_mm_destroy);
}
#endif

static void run_child(volatile unsigned char *mem, size_t page_size, size_t writes,
		      int profile)
{
	pid_t pid = fork();
	if (pid < 0)
		fail("fork");
	if (pid == 0) {
		for (size_t i = 0; i < writes; i++)
			mem[i * page_size] = 2;
		_exit(0);
	}

#ifdef MINUX_RUSAGE_BASE
	if (profile) {
		collect_child(pid);
		return;
	}
#else
	(void)profile;
#endif
	wait_child(pid);
}

static volatile unsigned char *prefault(size_t bytes, size_t page_size)
{
	volatile unsigned char *mem = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
					   MAP_PRIVATE | MAP_ANON, -1, 0);
	if (mem == MAP_FAILED)
		fail("mmap");
	for (size_t i = 0; i < bytes; i += page_size)
		mem[i] = 1;
	return mem;
}

static void check_parent(const volatile unsigned char *mem, size_t bytes, size_t page_size)
{
	for (size_t i = 0; i < bytes; i += page_size) {
		if (mem[i] != 1) {
			fprintf(stderr, "Parent page %zu changed\n", i / page_size);
			exit(EXIT_FAILURE);
		}
	}
}

/* 每批重新预写，首轮继承可写映射，后续轮次继承已写保护的映射。 */
static void measure_fresh(size_t mib, size_t page_size, int profile)
{
	size_t bytes = mib * 1024 * 1024;
	for (int batch = 0; batch <= BATCHES; batch++) {
		for (int j = 0; j < 2; j++) {
			size_t writes = (batch + j) % 2 * 1024;
			volatile unsigned char *mem = prefault(bytes, page_size);
			printf("fresh %zu %zu %d\n", mib, writes, batch);
			fflush(stdout);
			long long start = now_ns();
			run_child(mem, page_size, writes, profile);
			long long first = now_ns() - start;
			check_parent(mem, bytes, page_size);
			start = now_ns();
			for (int n = 0; n < ROUNDS; n++)
				run_child(mem, page_size, writes, profile);
			long long repeated = now_ns() - start;
			check_parent(mem, bytes, page_size);
			if (munmap((void *)mem, bytes) < 0)
				fail("munmap");
			printf("elapsed_ns %lld %lld\n", first, repeated);
		}
	}
	fflush(stdout);
}

static void measure(size_t mib, size_t page_size, int fixed)
{
	size_t bytes = mib * 1024 * 1024;
	size_t pages = bytes / page_size;
	volatile unsigned char *mem = bytes ? prefault(bytes, page_size) : NULL;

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
				run_child(mem, page_size, writes, 0);
			long long elapsed = now_ns() - start;
			if (batch > 0)
				samples[k][batch - 1] = elapsed;

			check_parent(mem, bytes, page_size);
		}
	}
	if (bytes && munmap((void *)mem, bytes) < 0)
		fail("munmap");

	for (int k = 0; k < cases; k++) {
		if (fixed) {
			printf("batch_ns %zu %zu", mib, dirty_pages[k]);
			for (int i = 0; i < BATCHES; i++)
				printf(" %lld", samples[k][i]);
			putchar('\n');
		}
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
	int fresh = argc == 2 && strcmp(argv[1], "--fresh") == 0;
	int profile = 0;
#ifdef MINUX_RUSAGE_BASE
	profile = argc == 2 && strcmp(argv[1], "--profile") == 0;
#endif
	if (argc > 2 || (argc == 2 && !fixed && !fresh && !profile && strcmp(argv[1], "--large") != 0)) {
		fprintf(stderr, "Usage: %s [--large | --fixed | --fresh"
#ifdef MINUX_RUSAGE_BASE
			" | --profile"
#endif
			"]\n", argv[0]);
		return EXIT_FAILURE;
	}
	long page_size = system_page_size();
	if (fresh || profile) {
		for (size_t mib = 16; mib <= 1024; mib *= 4)
			measure_fresh(mib, page_size, profile);
		return 0;
	}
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
