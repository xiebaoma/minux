/* 子进程只读继承的匿名页。整轮计时和分遍计时分别使用独立的子进程。 */
#include "fork_common.h"
#ifdef __APPLE__
#include <sys/resource.h>
#endif

enum { EMPTY, READ_ONCE, PROFILE, CASES };

struct scan {
	long long ns;
#ifdef __APPLE__
	long long faults;
#endif
};

struct samples {
	long long total[2][BATCHES];
	long long scan[2][BATCHES];
#ifdef __APPLE__
	long long faults[2][BATCHES];
#endif
};

static size_t scan_pages(const volatile unsigned char *mem, size_t bytes, size_t stride)
{
	size_t sum = 0;
	for (size_t i = 0; i < bytes; i += stride)
		sum += mem[i];
	return sum;
}

static void profile(int fd, const volatile unsigned char *mem, size_t bytes, size_t stride)
{
	struct scan passes[2];
	for (int i = 0; i < 2; i++) {
#ifdef __APPLE__
		struct rusage before, after;
		if (getrusage(RUSAGE_SELF, &before) < 0)
			_exit(2);
#endif
		long long start = now_ns();
		size_t sum = scan_pages(mem, bytes, stride);
		passes[i].ns = now_ns() - start;
#ifdef __APPLE__
		if (getrusage(RUSAGE_SELF, &after) < 0)
			_exit(2);
		passes[i].faults = (after.ru_minflt - before.ru_minflt) +
				   (after.ru_majflt - before.ru_majflt);
#endif
		if (sum != bytes / stride)
			_exit(1);
	}
	/* 两遍完成后一次发给父进程，管道通信在计时区间外。 */
	if (write(fd, passes, sizeof(passes)) != (ssize_t)sizeof(passes))
		_exit(3);
}

static long long median(long long *values)
{
	qsort(values, BATCHES, sizeof(*values), compare_time);
	return values[BATCHES / 2];
}

static void run_case(struct samples *samples, int mode, int batch, int fds[2],
		     const volatile unsigned char *mem, size_t bytes, size_t page_size)
{
	long long start = now_ns();
	pid_t pid = fork();
	if (pid < 0)
		fail("fork");
	if (pid == 0) {
		if (mode == READ_ONCE && scan_pages(mem, bytes, page_size) != bytes / page_size)
			_exit(1);
		if (mode == PROFILE)
			profile(fds[1], mem, bytes, page_size);
		_exit(0);
	}
	wait_child(pid);
	long long elapsed = now_ns() - start;
	if (mode != PROFILE) {
		samples->total[mode][batch] = elapsed;
		return;
	}

	struct scan passes[2];
	ssize_t n;
	do {
		n = read(fds[0], passes, sizeof(passes));
	} while (n < 0 && errno == EINTR);
	if (n != (ssize_t)sizeof(passes)) {
		fprintf(stderr, "Incomplete scan results\n");
		exit(EXIT_FAILURE);
	}
	for (int i = 0; i < 2; i++) {
		samples->scan[i][batch] = passes[i].ns;
#ifdef __APPLE__
		samples->faults[i][batch] = passes[i].faults;
#endif
	}
}

static void measure(size_t mib, size_t page_size)
{
	size_t bytes = mib * 1024 * 1024;
	size_t pages = bytes / page_size;
	volatile unsigned char *mem = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
					   MAP_PRIVATE | MAP_ANON, -1, 0);
	if (mem == MAP_FAILED)
		fail("mmap");
	for (size_t i = 0; i < bytes; i += page_size)
		mem[i] = 1;

	int fds[2];
	if (pipe(fds) < 0)
		fail("pipe");
	struct samples samples;
	/* 预热数据写入第 0 槽，首轮正式测量会覆盖它。 */
	for (int batch = 0; batch <= BATCHES; batch++) {
		for (int j = 0; j < CASES; j++) {
			int mode = (batch + j) % CASES;
			run_case(&samples, mode, batch ? batch - 1 : 0, fds, mem, bytes, page_size);
		}
	}
	close(fds[0]);
	close(fds[1]);
	if (munmap((void *)mem, bytes) < 0)
		fail("munmap");

	printf("%5zu %8zu", mib, pages);
	print_micros(median(samples.total[EMPTY]));
	print_micros(median(samples.total[READ_ONCE]));
	print_micros(median(samples.scan[0]));
	print_micros(median(samples.scan[1]));
#ifdef __APPLE__
	printf(" %9lld %9lld", median(samples.faults[0]), median(samples.faults[1]));
#endif
	putchar('\n');
	fflush(stdout);
}

int main(int argc, char **argv)
{
	if (argc > 2 || (argc == 2 && strcmp(argv[1], "--large") != 0)) {
		fprintf(stderr, "Usage: %s [--large]\n", argv[0]);
		return EXIT_FAILURE;
	}
	long page_size = system_page_size();
	printf("Page size: %ld bytes. Median of %d children per case.\n", page_size, BATCHES);
	printf("  MiB    pages      empty_us       read_us      first_us     second_us");
#ifdef __APPLE__
	printf("   faults1   faults2");
#endif
	putchar('\n');
	for (size_t mib = 1; mib <= (argc == 2 ? 1024 : 16); mib *= 4)
		measure(mib, page_size);
	return 0;
}
