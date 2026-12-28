/*
 * 跨平台用户态 VMA 基准测试（Minux / Linux / macOS）。
 * 使用固定种子的确定性生成器构造一份无交集、起始地址/长度/插入顺序均无规律的
 * 大规模 VMA 数据集，通过标准 POSIX 接口测量查找、缺页、映射、解除映射、拆分与 fork。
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

#define DATASET_SEED UINT64_C(0x564d415f32303236)

enum {
	FULL_BATCHES = 11,
	DEFAULT_VMAS = 32768,
	MIN_VMAS = 16,
	MAX_VMAS = 65536,
	GAP_OPS = 4096,
	UPDATE_OPS = 256,
	FORK_OPS = 10,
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

struct vma_region {
	uint32_t start_page; /* 相对测试区基址 base 的起始页偏移 */
	uint32_t len_pages;  /* 该段 VMA 页数（1 ~ 256 页不等） */
	uint32_t gap_start;  /* 紧邻该段之前的未映射空洞起始页偏移 */
	uint32_t gap_len;    /* 紧邻该段之前的未映射空洞页数（1 ~ 512 页不等） */
};

static const char names[CASES][12] = {
	"find_gap", "fault", "map_auto", "map_hint", "unmap", "split", "fork"
};

/* 多档混合尺寸，覆盖命中树内中大空洞以及跨过全部碎片空洞的自动映射场景。 */
static const uint32_t auto_size_classes[8] = {
	16, 32, 64, 128, 256, 384, 512, 600
};

/* 全程使用静态数组，避免运行期 malloc 干扰进程虚拟地址布局。 */
static struct vma_region dataset[MAX_VMAS];
static uint32_t insert_order[MAX_VMAS];
static uint32_t hint_gaps[MAX_VMAS];
static uint32_t split_vmas[MAX_VMAS];
static uint32_t num_hint_gaps;
static uint32_t num_split_vmas;
static uint64_t total_pages;

static long long elapsed[CASES][FULL_BATCHES + 1];
#ifdef MINUX_RUSAGE_BASE
static long long mm_phase[2][FULL_BATCHES + 1];
#endif
static unsigned char *gap_queries[GAP_OPS];
static int gap_results[GAP_OPS];
static uint32_t chosen[UPDATE_OPS];
static unsigned char *targets[UPDATE_OPS];
static size_t target_lens[UPDATE_OPS];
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

static int compare_u32(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a;
	uint32_t y = *(const uint32_t *)b;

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

/* SplitMix64：跨平台位级确定性伪随机数，保证 Minux / Linux / macOS 数据集完全一致。 */
static uint64_t next_rand64(uint64_t *state)
{
	uint64_t z = (*state += UINT64_C(0x9e3779b97f4a7c15));

	z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
	z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
	return z ^ (z >> 31);
}

/* 异构 VMA 长度分布（1 ~ 256 页）：覆盖单页小段、常规段与大缓冲区。 */
static uint32_t pick_vma_len(uint64_t *rng)
{
	uint64_t r = next_rand64(rng) % 100;

	if (r < 15)
		return 1U + (uint32_t)(next_rand64(rng) % 2);
	if (r < 60)
		return 3U + (uint32_t)(next_rand64(rng) % 6);
	if (r < 85)
		return 9U + (uint32_t)(next_rand64(rng) % 24);
	if (r < 97)
		return 33U + (uint32_t)(next_rand64(rng) % 64);
	return 97U + (uint32_t)(next_rand64(rng) % 160);
}

/* 长尾碎片化空洞分布（1 ~ 512 页）：大量小空洞夹杂随机散布的中/大/超大空洞。 */
static uint32_t pick_gap_len(uint64_t *rng)
{
	uint64_t r = next_rand64(rng) % 1000;

	if (r < 550)
		return 1U + (uint32_t)(next_rand64(rng) % 2);
	if (r < 800)
		return 3U + (uint32_t)(next_rand64(rng) % 5);
	if (r < 930)
		return 8U + (uint32_t)(next_rand64(rng) % 24);
	if (r < 985)
		return 32U + (uint32_t)(next_rand64(rng) % 96);
	return 128U + (uint32_t)(next_rand64(rng) % 385);
}

static void generate_dataset(unsigned int n)
{
	uint64_t rng = DATASET_SEED ^ ((uint64_t)n << 32);
	uint64_t cursor = 0;

	num_hint_gaps = 0;
	num_split_vmas = 0;
	for (unsigned int i = 0; i < n; i++) {
		uint32_t gap = pick_gap_len(&rng);
		uint32_t len = pick_vma_len(&rng);

		if (cursor + gap + len > UINT32_MAX)
			fail_msg("dataset page span overflow");
		dataset[i].gap_start = (uint32_t)cursor;
		dataset[i].gap_len = gap;
		cursor += gap;
		dataset[i].start_page = (uint32_t)cursor;
		dataset[i].len_pages = len;
		cursor += len;
		if (gap >= 3)
			hint_gaps[num_hint_gaps++] = i;
		if (len >= 3)
			split_vmas[num_split_vmas++] = i;
		insert_order[i] = i;
	}
	total_pages = cursor;

	/* 自检严格递增、无交集且至少保留 1 页空洞防合并。 */
	for (unsigned int i = 0; i < n; i++) {
		if (dataset[i].len_pages == 0 || dataset[i].gap_len == 0)
			fail_msg("invalid zero-length region or gap");
		if (i > 0 && dataset[i - 1].start_page + dataset[i - 1].len_pages >= dataset[i].start_page)
			fail_msg("overlapping or adjacent VMAs in dataset");
	}
	if (num_hint_gaps == 0 || num_split_vmas == 0)
		fail_msg("dataset lacks hintable gaps or splittable VMAs");

	/* 生成固定种子的乱序插入序列，打破单调建树与 slab 连续分配。 */
	for (unsigned int i = n - 1; i > 0; i--) {
		unsigned int j = (unsigned int)(next_rand64(&rng) % (i + 1));
		uint32_t tmp = insert_order[i];

		insert_order[i] = insert_order[j];
		insert_order[j] = tmp;
	}
}

static void dump_dataset_summary(unsigned int n, size_t ps)
{
	static uint32_t tmp[MAX_VMAS];
	unsigned int gap_buckets[5] = { 0 };
	unsigned int len_buckets[5] = { 0 };

	for (unsigned int i = 0; i < n; i++) {
		uint32_t g = dataset[i].gap_len;
		uint32_t l = dataset[i].len_pages;

		if (g <= 2) gap_buckets[0]++;
		else if (g <= 7) gap_buckets[1]++;
		else if (g <= 31) gap_buckets[2]++;
		else if (g <= 127) gap_buckets[3]++;
		else gap_buckets[4]++;

		if (l <= 2) len_buckets[0]++;
		else if (l <= 8) len_buckets[1]++;
		else if (l <= 32) len_buckets[2]++;
		else if (l <= 96) len_buckets[3]++;
		else len_buckets[4]++;
	}

	printf("Dataset: n=%u seed=0x%016llx page_bytes=%zu total_pages=%llu (~%llu MiB)\n",
	       n, (unsigned long long)DATASET_SEED, ps,
	       (unsigned long long)total_pages,
	       (unsigned long long)(total_pages * ps / (1024ULL * 1024ULL)));

	for (unsigned int i = 0; i < n; i++)
		tmp[i] = dataset[i].len_pages;
	qsort(tmp, n, sizeof(tmp[0]), compare_u32);
	printf("VMA len (pages): min=%u p50=%u p95=%u max=%u | buckets [1..2]=%u [3..8]=%u [9..32]=%u [33..96]=%u [97..256]=%u\n",
	       tmp[0], tmp[n / 2], tmp[(n * 95) / 100], tmp[n - 1],
	       len_buckets[0], len_buckets[1], len_buckets[2], len_buckets[3], len_buckets[4]);

	for (unsigned int i = 0; i < n; i++)
		tmp[i] = dataset[i].gap_len;
	qsort(tmp, n, sizeof(tmp[0]), compare_u32);
	printf("Gap len (pages): min=%u p50=%u p95=%u max=%u | buckets [1..2]=%u [3..7]=%u [8..31]=%u [32..127]=%u [128..512]=%u\n",
	       tmp[0], tmp[n / 2], tmp[(n * 95) / 100], tmp[n - 1],
	       gap_buckets[0], gap_buckets[1], gap_buckets[2], gap_buckets[3], gap_buckets[4]);
	printf("Eligible: hint_gaps(>=3p)=%u split_vmas(>=3p)=%u\n",
	       num_hint_gaps, num_split_vmas);
	printf("First 12 insertions (order -> [start_page, end_page) len_pages, prev_gap):\n");
	for (unsigned int k = 0; k < 12 && k < n; k++) {
		uint32_t i = insert_order[k];

		printf("  #%2u idx=%5u [%7u, %7u) len=%3u prev_gap=%3u\n",
		       k, i, dataset[i].start_page,
		       dataset[i].start_page + dataset[i].len_pages,
		       dataset[i].len_pages, dataset[i].gap_len);
	}
}

/* 从候选池 pool[0..pool_len) 中分层无重复抽取 step 个元素并随机打乱顺序。 */
static void sample_pool_stratified(const uint32_t *pool, unsigned int pool_len,
				   unsigned int step, uint64_t seed)
{
	for (unsigned int i = 0; i < step; i++) {
		unsigned int lo = (unsigned int)(((uint64_t)i * pool_len) / step);
		unsigned int hi = (unsigned int)(((uint64_t)(i + 1) * pool_len) / step);
		unsigned int pick = lo + (hi > lo ? (unsigned int)(next_rand64(&seed) % (hi - lo)) : 0);

		chosen[i] = pool ? pool[pick] : pick;
	}
	for (unsigned int i = step - 1; i > 0; i--) {
		unsigned int j = (unsigned int)(next_rand64(&seed) % (i + 1));
		uint32_t tmp = chosen[i];

		chosen[i] = chosen[j];
		chosen[j] = tmp;
	}
}

/*
 * 在提供 /proc/<pid>/maps 的系统（Minux 与 Linux）上核对测试区内的真实 VMA 区间；
 * macOS 无 /proc，遇到 ENOENT 时自动跳过。全程使用栈缓冲区，避免触发 malloc。
 */
static void check_maps_line(const char *line, uintptr_t lo, uintptr_t hi, size_t ps,
			    unsigned int n, int check_exact, uintptr_t *prev_end,
			    unsigned int *count)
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
	if (check_exact) {
		if (*count >= n)
			fail_msg("unexpected extra VMA in arena");
		uintptr_t want_start = lo + (uintptr_t)dataset[*count].start_page * ps;
		uintptr_t want_end = want_start + (uintptr_t)dataset[*count].len_pages * ps;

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
			      unsigned int expected_count, int check_exact)
{
	char path[48], chunk[2048], line[128];
	uintptr_t lo = (uintptr_t)base;
	uintptr_t hi = lo + (uintptr_t)total_pages * ps;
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
					check_maps_line(line, lo, hi, ps, n, check_exact,
							&prev_end, &count);
				line_len = 0;
			} else if (line_len + 1 < sizeof(line)) {
				line[line_len++] = c;
			}
		}
	}
	if (line_len > 0) {
		line[line_len] = '\0';
		check_maps_line(line, lo, hi, ps, n, check_exact, &prev_end, &count);
	}
	if (close(fd) < 0)
		fail("close /proc/<pid>/maps");
	if (count != expected_count) {
		fprintf(stderr, "vma_bench: expected %u VMAs in arena, got %u\n",
			expected_count, count);
		exit(EXIT_FAILURE);
	}
}

static void mmap_exact(unsigned char *addr, size_t len)
{
	void *got = mmap(addr, len, PROT_READ | PROT_WRITE,
			 MAP_PRIVATE | MAP_ANON, -1, 0);

	if (got == MAP_FAILED)
		fail("mmap exact");
	if (got != addr) {
		if (munmap(got, len) < 0)
			fail("munmap misplaced");
#if defined(MAP_FIXED) && !defined(MINUX_RUSAGE_BASE)
		got = mmap(addr, len, PROT_READ | PROT_WRITE,
			   MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
#endif
		if (got != addr) {
			fprintf(stderr, "vma_bench: failed to place mapping at %p (got %p)\n",
				(void *)addr, got);
			exit(EXIT_FAILURE);
		}
	}
}

static void restore_vma(unsigned char *addr, size_t len)
{
	if (munmap(addr, len) < 0)
		fail("munmap restore");
	mmap_exact(addr, len);
}

/*
 * 预留一整段干净的虚拟窗口并立即解除，再按乱序 insert_order[] 逐段映射到
 * 非均匀的 [start_page, start_page + len_pages)，获得真实散乱的节点内存分布与树形态。
 */
static unsigned char *build_layout(unsigned int n, size_t ps, int verify)
{
	size_t arena_bytes = (size_t)total_pages * ps;
	unsigned char *base = mmap(NULL, arena_bytes, PROT_READ | PROT_WRITE,
				   MAP_PRIVATE | MAP_ANON, -1, 0);

	if (base == MAP_FAILED)
		fail("mmap arena");
	if (munmap(base, arena_bytes) < 0)
		fail("munmap arena");
	for (unsigned int k = 0; k < n; k++) {
		uint32_t i = insert_order[k];
		unsigned char *addr = base + (size_t)dataset[i].start_page * ps;
		size_t len = (size_t)dataset[i].len_pages * ps;

		mmap_exact(addr, len);
	}
	if (verify)
		verify_arena_maps(base, n, ps, n, 1);
	return base;
}

static void bench_find_gap(unsigned char *base, unsigned int n, size_t ps, unsigned int batch)
{
	uint64_t seed = UINT64_C(0x9e3779b97f4a7c15) ^ ((uint64_t)batch * 97U) ^ n;

	for (unsigned int i = 0; i < GAP_OPS; i++) {
		unsigned int idx;

		if (n <= GAP_OPS) {
			idx = i % n;
		} else {
			unsigned int lo = (unsigned int)(((uint64_t)i * n) / GAP_OPS);
			unsigned int hi = (unsigned int)(((uint64_t)(i + 1) * n) / GAP_OPS);
			idx = lo + (hi > lo ? (unsigned int)(next_rand64(&seed) % (hi - lo)) : 0);
		}
		uint32_t off = (uint32_t)(next_rand64(&seed) % dataset[idx].gap_len);

		gap_queries[i] = base + (size_t)(dataset[idx].gap_start + off) * ps;
	}
	for (unsigned int i = GAP_OPS - 1; i > 0; i--) {
		unsigned int j = (unsigned int)(next_rand64(&seed) % (i + 1));
		unsigned char *tmp = gap_queries[i];

		gap_queries[i] = gap_queries[j];
		gap_queries[j] = tmp;
	}

	long long start = now_ns();
	for (unsigned int i = 0; i < GAP_OPS; i++)
		gap_results[i] = munmap(gap_queries[i], ps);
	elapsed[FIND_GAP][batch] = now_ns() - start;

	for (unsigned int i = 0; i < GAP_OPS; i++) {
		if (gap_results[i] != 0)
			fail_msg("munmap on unmapped gap failed");
	}
}

static void bench_fault(unsigned char *base, unsigned int n, size_t ps, unsigned int batch)
{
	unsigned int step = n < UPDATE_OPS ? n : UPDATE_OPS;
	unsigned int rounds = UPDATE_OPS / step;
	long long total_ns = 0;

	for (unsigned int r = 0; r < rounds; r++) {
		struct rusage ru_before, ru_after;
		uint64_t seed = UINT64_C(0x243f6a8885a308d3) ^ ((uint64_t)batch * 131U + r * 17U);

		sample_pool_stratified(NULL, n, step, seed);
		for (unsigned int i = 0; i < step; i++) {
			uint32_t idx = chosen[i];
			uint32_t off = (uint32_t)(next_rand64(&seed) % dataset[idx].len_pages);

			targets[i] = base + (size_t)(dataset[idx].start_page + off) * ps;
		}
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
			uint32_t idx = chosen[i];

			if (*(volatile unsigned char *)targets[i] != 1)
				fail_msg("faulted page lost written value");
			restore_vma(base + (size_t)dataset[idx].start_page * ps,
				    (size_t)dataset[idx].len_pages * ps);
		}
	}
	elapsed[FAULT][batch] = total_ns;
}

static void bench_map_auto(const unsigned char *base, unsigned int n, size_t ps, unsigned int batch)
{
	uint64_t seed = UINT64_C(0x13198a2e03707344) ^ ((uint64_t)batch * 211U);

	/* 256 次自动映射在 8 个尺寸档位上均衡分布并随机打乱顺序。 */
	for (unsigned int i = 0; i < UPDATE_OPS; i++)
		target_lens[i] = (size_t)auto_size_classes[i & 7U] * ps;
	for (unsigned int i = UPDATE_OPS - 1; i > 0; i--) {
		unsigned int j = (unsigned int)(next_rand64(&seed) % (i + 1));
		size_t tmp = target_lens[i];

		target_lens[i] = target_lens[j];
		target_lens[j] = tmp;
	}

	/* 交替只读与读写权限，避免相邻自动映射在 Linux / macOS 上被合并。 */
	long long start = now_ns();
	for (unsigned int i = 0; i < UPDATE_OPS; i++) {
		int prot = (i & 1) ? PROT_READ : (PROT_READ | PROT_WRITE);

		mapped[i] = mmap(NULL, target_lens[i], prot, MAP_PRIVATE | MAP_ANON, -1, 0);
	}
	elapsed[MAP_AUTO][batch] = now_ns() - start;

	for (unsigned int i = 0; i < UPDATE_OPS; i++) {
		if (mapped[i] == MAP_FAILED || ((uintptr_t)mapped[i] % ps) != 0)
			fail("mmap auto");
	}
	for (unsigned int i = 0; i < UPDATE_OPS; i++) {
		if (munmap(mapped[i], target_lens[i]) < 0)
			fail("munmap auto");
	}
	if (batch == 0)
		verify_arena_maps(base, n, ps, n, 1);
}

static void bench_hint_and_unmap(unsigned char *base, unsigned int n, size_t ps, unsigned int batch)
{
	unsigned int step = num_hint_gaps < UPDATE_OPS ? num_hint_gaps : UPDATE_OPS;
	unsigned int rounds = (UPDATE_OPS + step - 1) / step;
	unsigned int done = 0;
	long long map_ns = 0, unmap_ns = 0;

	for (unsigned int r = 0; r < rounds; r++) {
		unsigned int count = UPDATE_OPS - done < step ? UPDATE_OPS - done : step;
		uint64_t seed = UINT64_C(0xa4093822299f31d0) ^ ((uint64_t)batch * 193U + r * 29U);

		sample_pool_stratified(hint_gaps, num_hint_gaps, count, seed);
		for (unsigned int i = 0; i < count; i++) {
			const struct vma_region *reg = &dataset[chosen[i]];
			uint32_t usable = reg->gap_len - 2;
			uint32_t max_len = usable < 4 ? usable : 4;
			uint32_t len_p = 1U + (uint32_t)(next_rand64(&seed) % max_len);
			uint32_t slack = usable - len_p;
			uint32_t off = 1U + (slack ? (uint32_t)(next_rand64(&seed) % (slack + 1)) : 0);

			targets[i] = base + (size_t)(reg->gap_start + off) * ps;
			target_lens[i] = (size_t)len_p * ps;
		}

		long long t0 = now_ns();
		for (unsigned int i = 0; i < count; i++)
			mapped[i] = mmap(targets[i], target_lens[i], PROT_READ | PROT_WRITE,
					 MAP_PRIVATE | MAP_ANON, -1, 0);
		map_ns += now_ns() - t0;

		for (unsigned int i = 0; i < count; i++) {
			if (mapped[i] == MAP_FAILED || ((uintptr_t)mapped[i] % ps) != 0)
				fail("mmap hint");
		}
		if (batch == 0 && r == 0 && mapped[0] == targets[0])
			verify_arena_maps(base, n, ps, n + count, 0);

		t0 = now_ns();
		for (unsigned int i = 0; i < count; i++)
			op_errors[i] = munmap(mapped[i], target_lens[i]);
		unmap_ns += now_ns() - t0;

		for (unsigned int i = 0; i < count; i++) {
			if (op_errors[i] != 0)
				fail("munmap hint");
		}
		if (batch == 0 && r == 0)
			verify_arena_maps(base, n, ps, n, 1);
		done += count;
	}
	elapsed[MAP_HINT][batch] = map_ns;
	elapsed[UNMAP][batch] = unmap_ns;
}

static void bench_split(unsigned char *base, unsigned int n, size_t ps, unsigned int batch)
{
	unsigned int step = num_split_vmas < UPDATE_OPS ? num_split_vmas : UPDATE_OPS;
	unsigned int rounds = (UPDATE_OPS + step - 1) / step;
	unsigned int done = 0;
	long long split_ns = 0;

	for (unsigned int r = 0; r < rounds; r++) {
		unsigned int count = UPDATE_OPS - done < step ? UPDATE_OPS - done : step;
		uint64_t seed = UINT64_C(0x082efa98ec4e6c89) ^ ((uint64_t)batch * 257U + r * 43U);

		sample_pool_stratified(split_vmas, num_split_vmas, count, seed);
		for (unsigned int i = 0; i < count; i++) {
			const struct vma_region *reg = &dataset[chosen[i]];
			uint32_t off = 1U + (uint32_t)(next_rand64(&seed) % (reg->len_pages - 2));

			targets[i] = base + (size_t)(reg->start_page + off) * ps;
		}

		long long t0 = now_ns();
		for (unsigned int i = 0; i < count; i++)
			op_errors[i] = munmap(targets[i], ps);
		split_ns += now_ns() - t0;

		for (unsigned int i = 0; i < count; i++) {
			if (op_errors[i] != 0)
				fail("munmap split");
		}
		if (batch == 0 && r == 0) {
			/* 校验拆分后的左右两段 VMA 均可正常访问。 */
			volatile unsigned char *left = targets[0] - ps;
			volatile unsigned char *right = targets[0] + ps;

			*left = 0x5a;
			*right = 0xa5;
			if (*left != 0x5a || *right != 0xa5)
				fail_msg("split survivor pages inaccessible");
			verify_arena_maps(base, n, ps, n + count, 0);
		}
		for (unsigned int i = 0; i < count; i++) {
			const struct vma_region *reg = &dataset[chosen[i]];

			restore_vma(base + (size_t)reg->start_page * ps,
				    (size_t)reg->len_pages * ps);
		}
		if (batch == 0 && r == 0)
			verify_arena_maps(base, n, ps, n, 1);
		done += count;
	}
	elapsed[SPLIT][batch] = split_ns;
}

static void bench_fork(unsigned int batch)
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
	elapsed[FORK][batch] = now_ns() - start;

#ifdef MINUX_RUSAGE_BASE
	if (getrusage(RUSAGE_CHILDREN, &after) < 0)
		fail("getrusage");
	mm_phase[0][batch] =
		(long long)(after.ru_mm_dup.elapsed_ns - before.ru_mm_dup.elapsed_ns);
	mm_phase[1][batch] =
		(long long)(after.ru_mm_destroy.elapsed_ns - before.ru_mm_destroy.elapsed_ns);
#endif
}

static void run_driver(enum driver drv, unsigned char *base, unsigned int n,
		       size_t ps, unsigned int batch)
{
	switch (drv) {
	case DRV_FIND_GAP:
		bench_find_gap(base, n, ps, batch);
		break;
	case DRV_FAULT:
		bench_fault(base, n, ps, batch);
		break;
	case DRV_MAP_AUTO:
		bench_map_auto(base, n, ps, batch);
		break;
	case DRV_HINT_UNMAP:
		bench_hint_and_unmap(base, n, ps, batch);
		break;
	case DRV_SPLIT:
		bench_split(base, n, ps, batch);
		break;
	case DRV_FORK:
		bench_fork(batch);
		break;
	default:
		break;
	}
}

static long long median_ns_per_op(const long long *series, unsigned int batches, unsigned int ops)
{
	long long sorted[FULL_BATCHES];

	for (unsigned int i = 0; i < batches; i++)
		sorted[i] = series[i + 1];
	qsort(sorted, batches, sizeof(sorted[0]), compare_ll);
	return (sorted[batches / 2] + ops / 2) / ops;
}

static void print_summary(unsigned int n, size_t ps, unsigned int batches)
{
	printf("\nVMAs: %u, span: %llu pages (~%llu MiB), page size: %zu bytes. Median ns/op across %u batches:\n",
	       n, (unsigned long long)total_pages,
	       (unsigned long long)(total_pages * ps / (1024ULL * 1024ULL)),
	       ps, batches);
	printf("%12s %12s\n", "workload", "median_ns");
	for (unsigned int w = 0; w < CASES; w++) {
		unsigned int ops = workload_ops((enum workload)w);

		printf("%12s %12lld\n", names[w], median_ns_per_op(elapsed[w], batches, ops));
	}
#ifdef MINUX_RUSAGE_BASE
	printf("%12s %12lld\n", "mm_dup", median_ns_per_op(mm_phase[0], batches, FORK_OPS));
	printf("%12s %12lld\n", "mm_destroy", median_ns_per_op(mm_phase[1], batches, FORK_OPS));
#endif
	fflush(stdout);
}

static void usage(const char *prog)
{
	fprintf(stderr, "Usage: %s [--smoke] [--vmas N] [--dump-dataset]\n", prog);
	exit(EXIT_FAILURE);
}

int main(int argc, char **argv)
{
	int smoke = 0;
	int dump = 0;
	unsigned int n = DEFAULT_VMAS;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--smoke") == 0) {
			smoke = 1;
		} else if (strcmp(argv[i], "--dump-dataset") == 0) {
			dump = 1;
		} else if (strcmp(argv[i], "--vmas") == 0 && i + 1 < argc) {
			char *end = NULL;
			unsigned long v = strtoul(argv[++i], &end, 10);

			if (!end || *end != '\0' || v < MIN_VMAS || v > MAX_VMAS)
				usage(argv[0]);
			n = (unsigned int)v;
		} else {
			usage(argv[0]);
		}
	}

	size_t ps = system_page_size();

	generate_dataset(n);
	if (dump) {
		dump_dataset_summary(n, ps);
		return 0;
	}

	unsigned int batches = smoke ? 1 : FULL_BATCHES;
	size_t arena_bytes = (size_t)total_pages * ps;

	printf("vma_begin %s %u %zu %u %llu %016llx\n",
	       smoke ? "smoke" : "full", batches, ps, n,
	       (unsigned long long)total_pages, (unsigned long long)DATASET_SEED);
	fflush(stdout);

	/*
	 * 每批按同一份无规律数据集乱序重建测试区并在批末释放，避免跨批累积 slab 漂移；
	 * 第 0 批预热并经 /proc/<pid>/maps 核对全部区间，第 1..batches 批轮换场景顺序。
	 */
	for (unsigned int batch = 0; batch <= batches; batch++) {
		unsigned char *base = build_layout(n, ps, batch == 0);

		for (unsigned int k = 0; k < DRIVERS; k++)
			run_driver((enum driver)((batch + k) % DRIVERS), base, n, ps, batch);
		if (munmap(base, arena_bytes) < 0)
			fail("munmap teardown");
		if (batch == 0 || batch == batches)
			verify_arena_maps(base, n, ps, 0, 0);
	}

	for (unsigned int w = 0; w < CASES; w++) {
		unsigned int ops = workload_ops((enum workload)w);

		printf("vma_ns %u %s %u", n, names[w], ops);
		for (unsigned int b = 1; b <= batches; b++) {
			if (elapsed[w][b] <= 0)
				fail_msg("non-positive elapsed sample");
			printf(" %lld", elapsed[w][b]);
		}
		putchar('\n');
	}
#ifdef MINUX_RUSAGE_BASE
	static const char phase_names[2][8] = { "dup", "destroy" };

	for (unsigned int p = 0; p < 2; p++) {
		printf("vma_mm %u %s %u", n, phase_names[p], (unsigned int)FORK_OPS);
		for (unsigned int b = 1; b <= batches; b++) {
			if (mm_phase[p][b] <= 0)
				fail_msg("non-positive mm phase sample");
			printf(" %lld", mm_phase[p][b]);
		}
		putchar('\n');
	}
#endif
	puts("vma_end");
	if (!smoke)
		print_summary(n, ps, batches);
	fflush(stdout);
	return 0;
}
