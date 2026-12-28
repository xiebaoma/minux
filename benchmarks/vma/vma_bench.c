/*
 * 跨平台用户态 VMA 基准测试（Minux / Linux / macOS）。
 * 通过标准 POSIX 接口测量 VMA 查找、缺页、映射、解除映射、拆分与 fork。
 */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef MAP_ANON
#define MAP_ANON MAP_ANONYMOUS
#endif

enum {
	FULL_BATCHES = 11,
	NUM_SIZES = 5,
	MAX_VMAS = 4096,
	GAP_OPS = 4096,
	UPDATE_OPS = 64,
	FORK_OPS = 16,
	/* 每个槽位 6 页：前 3 页未映射空洞（中间页用于独立 hint 插入），后 3 页为 VMA。 */
	SLOT_PAGES = 6,
	GAP_PAGES = 3,
	VMA_PAGES = 3,
	AUTO_PAGES = 4,
};

enum workload {
	FIND_GAP,
	FAULT,
	MAP_AUTO,
	MAP_HINT,
	UNMAP,
	SPLIT,
	FORK,
	CASES
};

enum driver {
	DRV_FIND_GAP,
	DRV_FAULT,
	DRV_MAP_AUTO,
	DRV_HINT_UNMAP,
	DRV_SPLIT,
	DRV_FORK,
	DRIVERS
};

static const unsigned int sizes[NUM_SIZES] = { 16, 64, 256, 1024, 4096 };

static const char names[CASES][12] = {
	"find_gap", "fault", "map_auto", "map_hint", "unmap", "split", "fork"
};

/* 使用静态数组避免运行期堆分配干扰 mmap 地址空间布局。 */
static long long elapsed[NUM_SIZES][CASES][FULL_BATCHES + 1];
#ifdef MINUX_RUSAGE_BASE
static long long mm_phase[NUM_SIZES][2][FULL_BATCHES + 1];
#endif
static unsigned int gap_order[GAP_OPS];
static unsigned int perm[MAX_VMAS];
static unsigned char *gap_queries[GAP_OPS];
static int gap_results[GAP_OPS];
static unsigned char *targets[UPDATE_OPS];
static void *mapped[UPDATE_OPS];
static int op_errors[UPDATE_OPS];

static void fail(const char *op)
{
	perror(op);
	exit(EXIT_FAILURE);
}

static void fail_msg(const char *msg)
{
	fprintf(stderr, "vma_bench: %s\n", msg);
	exit(EXIT_FAILURE);
}

static long long now_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
		fail("clock_gettime");
	return (long long)ts.tv_sec * 1000000000LL + (long long)ts.tv_nsec;
}

static size_t system_page_size(void)
{
#ifdef _SC_PAGESIZE
	long ps = sysconf(_SC_PAGESIZE);

	if (ps <= 0)
		fail("sysconf");
	return (size_t)ps;
#else
	return 4096;
#endif
}

static unsigned int workload_ops(enum workload w)
{
	if (w == FIND_GAP)
		return GAP_OPS;
	if (w == FORK)
		return FORK_OPS;
	return UPDATE_OPS;
}

static int compare_ll(const void *a, const void *b)
{
	long long x = *(const long long *)a;
	long long y = *(const long long *)b;

	return (x > y) - (x < y);
}

static void wait_child(pid_t pid)
{
	int status;

	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			fail("waitpid");
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		fprintf(stderr, "vma_bench: child %d failed (status %#x)\n", (int)pid, status);
		exit(EXIT_FAILURE);
	}
}

static uint32_t next_rand(uint32_t *state)
{
	uint32_t x = *state;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	*state = x;
	return x;
}

/* 每个位置出现相同次数，保证不同规模下的空洞查询分布一致。 */
static void shuffle_gaps(unsigned int n, unsigned int batch)
{
	uint32_t seed = 0x9e3779b9U + batch * 97U + n;

	for (unsigned int i = 0; i < GAP_OPS; i++) {
		unsigned int j = next_rand(&seed) % (i + 1);

		gap_order[i] = gap_order[j];
		gap_order[j] = i % n;
	}
}

/* 生成 [0, n) 的无重复随机排列，确保同一轮内每个目标 VMA 或空洞只操作一次。 */
static void shuffle_unique(unsigned int n, uint32_t seed)
{
	for (unsigned int i = 0; i < n; i++) {
		unsigned int j = next_rand(&seed) % (i + 1);

		perm[i] = perm[j];
		perm[j] = i;
	}
}

static unsigned char *slot_gap_mid(unsigned char *base, size_t ps, unsigned int i)
{
	return base + ((size_t)SLOT_PAGES * i + 1) * ps;
}

static unsigned char *slot_vma_base(unsigned char *base, size_t ps, unsigned int i)
{
	return base + ((size_t)SLOT_PAGES * i + GAP_PAGES) * ps;
}

static unsigned char *slot_vma_mid(unsigned char *base, size_t ps, unsigned int i)
{
	return slot_vma_base(base, ps, i) + ps;
}

/*
 * 在提供 /proc/<pid>/maps 的系统（Minux 与 Linux）上核对测试区内的真实 VMA 区间；
 * macOS 无 /proc，遇到 ENOENT 时自动跳过。全程使用栈缓冲区，避免触发 malloc。
 */
static void check_maps_line(const char *line, uintptr_t lo, uintptr_t hi, size_t ps,
			    int check_three_page, uintptr_t *prev_end, unsigned int *count)
{
	char *dash = NULL, *space = NULL;
	unsigned long start = strtoul(line, &dash, 16);

	if (dash == line || *dash != '-')
		fail_msg("malformed /proc/<pid>/maps start address");
	unsigned long end = strtoul(dash + 1, &space, 16);

	if (space == dash + 1 || *space != ' ' || start >= end)
		fail_msg("malformed /proc/<pid>/maps end address");
	if (end <= lo || start >= hi)
		return;
	if (start < lo || end > hi || start < *prev_end)
		fail_msg("VMA in arena is out of bounds or unordered");
	if (check_three_page) {
		uintptr_t want_start = lo + ((size_t)SLOT_PAGES * (*count) + GAP_PAGES) * ps;
		uintptr_t want_end = want_start + VMA_PAGES * ps;

		if ((uintptr_t)start != want_start || (uintptr_t)end != want_end) {
			fprintf(stderr, "vma_bench: VMA %u expected [%#lx, %#lx), got [%#lx, %#lx)\n",
				*count, (unsigned long)want_start, (unsigned long)want_end,
				start, end);
			exit(EXIT_FAILURE);
		}
	}
	*prev_end = (uintptr_t)end;
	(*count)++;
}

static void verify_arena_maps(const unsigned char *base, unsigned int n, size_t ps,
			      unsigned int expected_count, int check_three_page)
{
	char path[48], chunk[2048], line[128];
	uintptr_t lo = (uintptr_t)base;
	uintptr_t hi = lo + (size_t)SLOT_PAGES * n * ps;
	uintptr_t prev_end = lo;
	unsigned int count = 0;
	size_t line_len = 0;

	snprintf(path, sizeof(path), "/proc/%d/maps", (int)getpid());
	int fd = open(path, O_RDONLY);

	if (fd < 0) {
		if (errno == ENOENT)
			return;
		fail("open /proc/<pid>/maps");
	}
	for (;;) {
		ssize_t got = read(fd, chunk, sizeof(chunk));

		if (got < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			fail("read /proc/<pid>/maps");
		}
		if (got == 0)
			break;
		for (ssize_t i = 0; i < got; i++) {
			char c = chunk[i];

			if (c == '\n') {
				line[line_len] = '\0';
				if (line_len > 0)
					check_maps_line(line, lo, hi, ps, check_three_page,
							&prev_end, &count);
				line_len = 0;
			} else if (line_len + 1 < sizeof(line)) {
				line[line_len++] = c;
			}
		}
	}
	if (line_len > 0) {
		line[line_len] = '\0';
		check_maps_line(line, lo, hi, ps, check_three_page, &prev_end, &count);
	}
	if (close(fd) < 0)
		fail("close /proc/<pid>/maps");
	if (count != expected_count) {
		fprintf(stderr, "vma_bench: expected %u VMAs in arena, got %u\n",
			expected_count, count);
		exit(EXIT_FAILURE);
	}
}

/*
 * 先预留整段连续虚拟区间，再自高向低挖出 3 页宽空洞，得到 n 个互不相邻、
 * 不会被内核自动合并的 3 页匿名 VMA。
 */
static unsigned char *build_layout(unsigned int n, size_t ps)
{
	size_t arena_bytes = (size_t)SLOT_PAGES * n * ps;
	unsigned char *base = mmap(NULL, arena_bytes, PROT_READ | PROT_WRITE,
				   MAP_PRIVATE | MAP_ANON, -1, 0);

	if (base == MAP_FAILED)
		fail("mmap arena");
	for (unsigned int i = n; i > 0; i--) {
		unsigned char *gap = base + (size_t)SLOT_PAGES * (i - 1) * ps;

		if (munmap(gap, GAP_PAGES * ps) < 0)
			fail("munmap layout gap");
	}
	verify_arena_maps(base, n, ps, n, 1);
	return base;
}

static void restore_vma(unsigned char *addr, size_t ps)
{
	size_t len = VMA_PAGES * ps;

	if (munmap(addr, len) < 0)
		fail("munmap restore");
	void *got = mmap(addr, len, PROT_READ | PROT_WRITE,
			 MAP_PRIVATE | MAP_ANON, -1, 0);

	if (got == MAP_FAILED)
		fail("mmap restore");
	if (got != addr) {
		if (munmap(got, len) < 0)
			fail("munmap misplaced");
#if defined(MAP_FIXED) && !defined(MINUX_RUSAGE_BASE)
		got = mmap(addr, len, PROT_READ | PROT_WRITE,
			   MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
#endif
		if (got != addr)
			fail_msg("failed to restore VMA at original address");
	}
}

static void bench_find_gap(unsigned char *base, unsigned int n, size_t ps,
			   unsigned int size_idx, unsigned int batch)
{
	shuffle_gaps(n, batch);
	for (unsigned int i = 0; i < GAP_OPS; i++)
		gap_queries[i] = slot_gap_mid(base, ps, gap_order[i]);

	long long start = now_ns();
	for (unsigned int i = 0; i < GAP_OPS; i++)
		gap_results[i] = munmap(gap_queries[i], ps);
	elapsed[size_idx][FIND_GAP][batch] = now_ns() - start;

	for (unsigned int i = 0; i < GAP_OPS; i++) {
		if (gap_results[i] != 0)
			fail_msg("munmap on unmapped gap failed");
	}
}

static void bench_fault(unsigned char *base, unsigned int n, size_t ps,
			unsigned int size_idx, unsigned int batch)
{
	unsigned int step = n < UPDATE_OPS ? n : UPDATE_OPS;
	unsigned int rounds = UPDATE_OPS / step;
	long long total_ns = 0;

	for (unsigned int r = 0; r < rounds; r++) {
		struct rusage ru_before, ru_after;

		shuffle_unique(n, 0x243f6a88U + batch * 131U + r * 17U + n);
		for (unsigned int i = 0; i < step; i++)
			targets[i] = slot_vma_mid(base, ps, perm[i]);
		if (batch == 0 && r == 0 && getrusage(RUSAGE_SELF, &ru_before) < 0)
			fail("getrusage");

		long long t0 = now_ns();
		for (unsigned int i = 0; i < step; i++)
			*(volatile unsigned char *)targets[i] = 1;
		total_ns += now_ns() - t0;

		if (batch == 0 && r == 0) {
			if (getrusage(RUSAGE_SELF, &ru_after) < 0)
				fail("getrusage");
			long faults = (ru_after.ru_minflt - ru_before.ru_minflt) +
				      (ru_after.ru_majflt - ru_before.ru_majflt);
			if (faults < (long)step)
				fail_msg("expected demand page faults on unpopulated VMAs");
		}
		for (unsigned int i = 0; i < step; i++) {
			if (*(volatile unsigned char *)targets[i] != 1)
				fail_msg("faulted page lost written value");
			restore_vma(slot_vma_base(base, ps, perm[i]), ps);
		}
	}
	elapsed[size_idx][FAULT][batch] = total_ns;
}

static void bench_map_auto(size_t ps, unsigned int size_idx, unsigned int batch)
{
	size_t len = AUTO_PAGES * ps;

	/* 交替使用只读与读写权限，防止相邻自动映射被内核合并为单个 VMA。 */
	long long start = now_ns();
	for (unsigned int i = 0; i < UPDATE_OPS; i++) {
		int prot = (i & 1) ? PROT_READ : (PROT_READ | PROT_WRITE);

		mapped[i] = mmap(NULL, len, prot, MAP_PRIVATE | MAP_ANON, -1, 0);
	}
	elapsed[size_idx][MAP_AUTO][batch] = now_ns() - start;

	for (unsigned int i = 0; i < UPDATE_OPS; i++) {
		if (mapped[i] == MAP_FAILED || ((uintptr_t)mapped[i] % ps) != 0)
			fail("mmap auto");
	}
	for (unsigned int i = 0; i < UPDATE_OPS; i++) {
		if (munmap(mapped[i], len) < 0)
			fail("munmap auto");
	}
}

static void bench_hint_and_unmap(unsigned char *base, unsigned int n, size_t ps,
				 unsigned int size_idx, unsigned int batch)
{
	unsigned int step = n < UPDATE_OPS ? n : UPDATE_OPS;
	unsigned int rounds = UPDATE_OPS / step;
	long long map_ns = 0, unmap_ns = 0;

	for (unsigned int r = 0; r < rounds; r++) {
		shuffle_unique(n, 0x85a308d3U + batch * 193U + r * 29U + n);
		for (unsigned int i = 0; i < step; i++)
			targets[i] = slot_gap_mid(base, ps, perm[i]);

		long long t0 = now_ns();
		for (unsigned int i = 0; i < step; i++)
			mapped[i] = mmap(targets[i], ps, PROT_READ | PROT_WRITE,
					 MAP_PRIVATE | MAP_ANON, -1, 0);
		map_ns += now_ns() - t0;

		for (unsigned int i = 0; i < step; i++) {
			if (mapped[i] == MAP_FAILED || ((uintptr_t)mapped[i] % ps) != 0)
				fail("mmap hint");
		}
		if (batch == 0 && r == 0 && mapped[0] == targets[0])
			verify_arena_maps(base, n, ps, n + step, 0);

		t0 = now_ns();
		for (unsigned int i = 0; i < step; i++)
			op_errors[i] = munmap(mapped[i], ps);
		unmap_ns += now_ns() - t0;

		for (unsigned int i = 0; i < step; i++) {
			if (op_errors[i] != 0)
				fail("munmap hint");
		}
		if (batch == 0 && r == 0)
			verify_arena_maps(base, n, ps, n, 1);
	}
	elapsed[size_idx][MAP_HINT][batch] = map_ns;
	elapsed[size_idx][UNMAP][batch] = unmap_ns;
}

static void bench_split(unsigned char *base, unsigned int n, size_t ps,
			unsigned int size_idx, unsigned int batch)
{
	unsigned int step = n < UPDATE_OPS ? n : UPDATE_OPS;
	unsigned int rounds = UPDATE_OPS / step;
	long long split_ns = 0;

	for (unsigned int r = 0; r < rounds; r++) {
		shuffle_unique(n, 0x13198a2eU + batch * 257U + r * 43U + n);
		for (unsigned int i = 0; i < step; i++)
			targets[i] = slot_vma_mid(base, ps, perm[i]);

		long long t0 = now_ns();
		for (unsigned int i = 0; i < step; i++)
			op_errors[i] = munmap(targets[i], ps);
		split_ns += now_ns() - t0;

		for (unsigned int i = 0; i < step; i++) {
			if (op_errors[i] != 0)
				fail("munmap split");
		}
		if (batch == 0 && r == 0) {
			/* 校验拆分后的左右两段单页 VMA 均可正常访问。 */
			volatile unsigned char *left = targets[0] - ps;
			volatile unsigned char *right = targets[0] + ps;

			*left = 0x5a;
			*right = 0xa5;
			if (*left != 0x5a || *right != 0xa5)
				fail_msg("split survivor pages inaccessible");
			verify_arena_maps(base, n, ps, n + step, 0);
		}
		for (unsigned int i = 0; i < step; i++)
			restore_vma(slot_vma_base(base, ps, perm[i]), ps);
		if (batch == 0 && r == 0)
			verify_arena_maps(base, n, ps, n, 1);
	}
	elapsed[size_idx][SPLIT][batch] = split_ns;
}

static void bench_fork(unsigned int size_idx, unsigned int batch)
{
#ifdef MINUX_RUSAGE_BASE
	struct rusage before, after;

	if (getrusage(RUSAGE_CHILDREN, &before) < 0)
		fail("getrusage");
#endif
	fflush(stdout);
	long long start = now_ns();
	for (unsigned int i = 0; i < FORK_OPS; i++) {
		pid_t pid = fork();

		if (pid < 0)
			fail("fork");
		if (pid == 0)
			_exit(0);
		wait_child(pid);
	}
	elapsed[size_idx][FORK][batch] = now_ns() - start;

#ifdef MINUX_RUSAGE_BASE
	if (getrusage(RUSAGE_CHILDREN, &after) < 0)
		fail("getrusage");
	mm_phase[size_idx][0][batch] =
		(long long)(after.ru_mm_dup.elapsed_ns - before.ru_mm_dup.elapsed_ns);
	mm_phase[size_idx][1][batch] =
		(long long)(after.ru_mm_destroy.elapsed_ns - before.ru_mm_destroy.elapsed_ns);
#endif
}

static void run_driver(enum driver drv, unsigned char *base, unsigned int n,
		       size_t ps, unsigned int size_idx, unsigned int batch)
{
	switch (drv) {
	case DRV_FIND_GAP:
		bench_find_gap(base, n, ps, size_idx, batch);
		break;
	case DRV_FAULT:
		bench_fault(base, n, ps, size_idx, batch);
		break;
	case DRV_MAP_AUTO:
		bench_map_auto(ps, size_idx, batch);
		break;
	case DRV_HINT_UNMAP:
		bench_hint_and_unmap(base, n, ps, size_idx, batch);
		break;
	case DRV_SPLIT:
		bench_split(base, n, ps, size_idx, batch);
		break;
	case DRV_FORK:
		bench_fork(size_idx, batch);
		break;
	default:
		break;
	}
}

static void run_size(unsigned int size_idx, unsigned int n, size_t ps, unsigned int batches)
{
	size_t arena_bytes = (size_t)SLOT_PAGES * n * ps;
	unsigned char *base = build_layout(n, ps);

	/* 第 0 批预热，后续批次轮换各场景执行顺序。 */
	for (unsigned int batch = 0; batch <= batches; batch++) {
		for (unsigned int k = 0; k < DRIVERS; k++)
			run_driver((enum driver)((batch + k) % DRIVERS),
				   base, n, ps, size_idx, batch);
	}
	if (munmap(base, arena_bytes) < 0)
		fail("munmap teardown");
	verify_arena_maps(base, n, ps, 0, 0);

	for (unsigned int w = 0; w < CASES; w++) {
		unsigned int ops = workload_ops((enum workload)w);

		printf("vma_ns %u %s %u", n, names[w], ops);
		for (unsigned int b = 1; b <= batches; b++) {
			if (elapsed[size_idx][w][b] <= 0)
				fail_msg("non-positive elapsed sample");
			printf(" %lld", elapsed[size_idx][w][b]);
		}
		putchar('\n');
	}
#ifdef MINUX_RUSAGE_BASE
	static const char phase_names[2][8] = { "dup", "destroy" };

	for (unsigned int p = 0; p < 2; p++) {
		printf("vma_mm %u %s %u", n, phase_names[p], (unsigned int)FORK_OPS);
		for (unsigned int b = 1; b <= batches; b++) {
			if (mm_phase[size_idx][p][b] <= 0)
				fail_msg("non-positive mm phase sample");
			printf(" %lld", mm_phase[size_idx][p][b]);
		}
		putchar('\n');
	}
#endif
	fflush(stdout);
}

static long long median_ns_per_op(const long long *series, unsigned int batches, unsigned int ops)
{
	long long sorted[FULL_BATCHES];

	for (unsigned int i = 0; i < batches; i++)
		sorted[i] = series[i + 1];
	qsort(sorted, batches, sizeof(sorted[0]), compare_ll);
	return (sorted[batches / 2] + ops / 2) / ops;
}

static void print_summary(size_t ps, unsigned int batches)
{
	printf("\nPage size: %zu bytes. Median ns/op across %u batches:\n", ps, batches);
	printf("%6s", "vmas");
	for (unsigned int w = 0; w < CASES; w++)
		printf(" %10s", names[w]);
#ifdef MINUX_RUSAGE_BASE
	printf(" %10s %10s", "mm_dup", "mm_destroy");
#endif
	putchar('\n');

	for (unsigned int s = 0; s < NUM_SIZES; s++) {
		printf("%6u", sizes[s]);
		for (unsigned int w = 0; w < CASES; w++) {
			unsigned int ops = workload_ops((enum workload)w);

			printf(" %10lld", median_ns_per_op(elapsed[s][w], batches, ops));
		}
#ifdef MINUX_RUSAGE_BASE
		for (unsigned int p = 0; p < 2; p++)
			printf(" %10lld", median_ns_per_op(mm_phase[s][p], batches, FORK_OPS));
#endif
		putchar('\n');
	}
	fflush(stdout);
}

int main(int argc, char **argv)
{
	int smoke = argc == 2 && strcmp(argv[1], "--smoke") == 0;

	if (argc > 2 || (argc == 2 && !smoke)) {
		fprintf(stderr, "Usage: %s [--smoke]\n", argv[0]);
		return EXIT_FAILURE;
	}
	unsigned int batches = smoke ? 1 : FULL_BATCHES;
	size_t ps = system_page_size();

	printf("vma_begin %s %u %zu\n", smoke ? "smoke" : "full", batches, ps);
	fflush(stdout);
	for (unsigned int i = 0; i < NUM_SIZES; i++)
		run_size(i, sizes[i], ps, batches);
	puts("vma_end");
	if (!smoke)
		print_summary(ps, batches);
	fflush(stdout);
	return 0;
}
