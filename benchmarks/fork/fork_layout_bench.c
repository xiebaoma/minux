/* x86-64 QEMU：对齐 1 GiB 预写区，比较相同写入量覆盖不同数量的末级页表。 */
#include "fork_common.h"
#include <sys/resource.h>
#include <stdint.h>

/* 每张末级页表覆盖 512 个 4 KiB 页，分散写入每张表的前两页。 */
enum { EMPTY, PACKED, SCATTERED, FULL, CASES };

static void run(volatile unsigned char *mem, size_t pages, size_t stride, int mode)
{
	pid_t pid = fork();
	if (pid < 0)
		fail("fork");
	if (pid == 0) {
		size_t count = mode == EMPTY ? 0 : mode == FULL ? pages : 1024;
		for (size_t i = 0; i < count; i++) {
			size_t page = mode == SCATTERED ? (i / 2) * 512 + i % 2 : i;
			mem[page * stride] = 2;
		}
		_exit(0);
	}
	wait_child(pid);
}

int main(void)
{
	size_t bytes = 1024UL * 1024 * 1024;
	size_t stride = system_page_size();
	size_t pages = bytes / stride;
	volatile unsigned char *mem = mmap((void *)0x40000000UL, bytes,
		PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (mem == MAP_FAILED)
		fail("mmap");
	if (stride != 4096 || (uintptr_t)mem % (512 * stride))
		return 1;
	for (size_t i = 0; i < bytes; i += stride)
		mem[i] = 1;

	long long times[CASES][BATCHES];
	for (int batch = 0; batch <= BATCHES; batch++) {
		for (int j = 0; j < CASES; j++) {
			int mode = (batch + j) % CASES;
			struct rusage before, after;
			if (getrusage(RUSAGE_CHILDREN, &before) < 0)
				fail("getrusage");
			long long start = now_ns();
			run(mem, pages, stride, mode);
			long long elapsed = now_ns() - start;
			if (getrusage(RUSAGE_CHILDREN, &after) < 0)
				fail("getrusage");
			for (size_t i = 0; i < bytes; i += stride)
				if (mem[i] != 1)
					return 2;
			printf("layout %d %d %lld %lu %lu\n", batch, mode, elapsed,
			       after.ru_mm_destroy.tables - before.ru_mm_destroy.tables,
			       after.ru_mm_destroy.refs - before.ru_mm_destroy.refs);
			fflush(stdout);
			if (batch)
				times[mode][batch - 1] = elapsed;
		}
	}
	for (int mode = 0; mode < CASES; mode++) {
		qsort(times[mode], BATCHES, sizeof(long long), compare_time);
		printf("mode %d", mode);
		print_micros(times[mode][BATCHES / 2]);
		putchar('\n');
	}
	return munmap((void *)mem, bytes) != 0;
}
