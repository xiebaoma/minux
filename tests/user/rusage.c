#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE_BYTES 4096UL

#define REQUIRE(cond) do { \
	if (!(cond)) { \
		int _cfd = open("/dev/console", O_WRONLY); \
		if (_cfd >= 0) { \
			dprintf(_cfd, "rusage fail line %d errno=%d\n", __LINE__, errno); \
			close(_cfd); \
		} \
		_exit(__LINE__ & 0x7f ? (__LINE__ & 0x7f) : 1); \
	} \
} while (0)

static uint64_t clock_ns(void)
{
	struct timespec ts;

	REQUIRE(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int64_t timeval_usec(const struct timeval *tv)
{
	REQUIRE(tv->tv_sec >= 0 && tv->tv_usec >= 0 && tv->tv_usec < 1000000L);
	return (int64_t)tv->tv_sec * 1000000LL + (int64_t)tv->tv_usec;
}

static void test_errors_and_abi(void)
{
	struct rusage ru;

	memset(&ru, 0xa5, sizeof(ru));
	errno = 777;
	REQUIRE(getrusage(RUSAGE_SELF, &ru) == 0 && errno == 777);
	REQUIRE(timeval_usec(&ru.ru_utime) >= 0 && timeval_usec(&ru.ru_stime) >= 0);
	REQUIRE(ru.ru_maxrss == 0 && ru.ru_ixrss == 0 && ru.ru_idrss == 0 && ru.ru_isrss == 0);
	REQUIRE(ru.ru_minflt >= 0 && ru.ru_majflt == 0 && ru.ru_nswap == 0);
	REQUIRE(ru.ru_inblock == 0 && ru.ru_oublock == 0);
	REQUIRE(ru.ru_msgsnd == 0 && ru.ru_msgrcv == 0 && ru.ru_nsignals == 0);
	REQUIRE(ru.ru_nvcsw >= 0 && ru.ru_nivcsw >= 0);

	/* RUSAGE_BOTH (-2) 为内核 wait4 内部语义，用户态 getrusage 须拒绝。 */
	REQUIRE(getrusage(-2, &ru) == -1 && errno == EINVAL);
	REQUIRE(getrusage(2, &ru) == -1 && errno == EINVAL);
	REQUIRE(getrusage(INT_MIN, &ru) == -1 && errno == EINVAL);
	REQUIRE(getrusage(INT_MAX, &ru) == -1 && errno == EINVAL);
	REQUIRE(getrusage(99, NULL) == -1 && errno == EINVAL);

	REQUIRE(getrusage(RUSAGE_SELF, NULL) == -1 && errno == EFAULT);
	REQUIRE(getrusage(RUSAGE_CHILDREN, NULL) == -1 && errno == EFAULT);
	REQUIRE(getrusage(RUSAGE_THREAD, NULL) == -1 && errno == EFAULT);

	void *ro = mmap(NULL, PAGE_BYTES, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	REQUIRE(ro != MAP_FAILED);
	REQUIRE(getrusage(RUSAGE_SELF, (struct rusage *)ro) == -1 && errno == EFAULT);
	REQUIRE(munmap(ro, PAGE_BYTES) == 0);

	unsigned char *edge = mmap(NULL, 2 * PAGE_BYTES, PROT_READ | PROT_WRITE,
				   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	REQUIRE(edge != MAP_FAILED);
	memset(edge, 0x5a, PAGE_BYTES);
	REQUIRE(munmap(edge + PAGE_BYTES, PAGE_BYTES) == 0);
	REQUIRE(getrusage(RUSAGE_SELF, (struct rusage *)(edge + PAGE_BYTES - 16)) == -1 &&
		errno == EFAULT);
	for (size_t i = PAGE_BYTES - 16; i < PAGE_BYTES; i++)
		REQUIRE(edge[i] == 0x5a);
	REQUIRE(munmap(edge, PAGE_BYTES) == 0);
}

static void test_demand_and_uaccess_faults(void)
{
	struct rusage r0, r1, r2, r3, rt;
	int pfd[2];

	memset(&r0, 0, sizeof(r0));
	memset(&r1, 0, sizeof(r1));
	memset(&r2, 0, sizeof(r2));
	memset(&r3, 0, sizeof(r3));
	memset(&rt, 0, sizeof(rt));

	REQUIRE(pipe(pfd) == 0);
	REQUIRE(write(pfd[1], "abcdefgh", 8) == 8);

	unsigned char *mem = mmap(NULL, 6 * PAGE_BYTES, PROT_READ | PROT_WRITE,
				  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	REQUIRE(mem != MAP_FAILED);
	volatile unsigned char *vmem = mem;

	/* 仅注册匿名 VMA 不产生缺页。 */
	REQUIRE(getrusage(RUSAGE_SELF, &r0) == 0);
	REQUIRE(getrusage(RUSAGE_SELF, &r1) == 0);
	REQUIRE(r1.ru_minflt == r0.ru_minflt && r1.ru_majflt == 0);

	/* 读访问触发两张匿名零页的次缺页。 */
	REQUIRE(vmem[0] == 0 && vmem[2 * PAGE_BYTES] == 0);
	REQUIRE(getrusage(RUSAGE_SELF, &r1) == 0);
	REQUIRE(r1.ru_minflt - r0.ru_minflt == 2 && r1.ru_majflt == 0);

	/* 重复读写已映射的可写匿名页不再产生缺页。 */
	vmem[0] = 0x11;
	vmem[2 * PAGE_BYTES] = 0x22;
	REQUIRE(vmem[0] == 0x11 && vmem[2 * PAGE_BYTES] == 0x22);
	REQUIRE(getrusage(RUSAGE_SELF, &r2) == 0);
	REQUIRE(r2.ru_minflt == r1.ru_minflt);

	/* 首次写另外两张匿名页各触发一次次缺页。 */
	vmem[PAGE_BYTES] = 0x33;
	vmem[3 * PAGE_BYTES] = 0x44;
	REQUIRE(getrusage(RUSAGE_SELF, &r2) == 0);
	REQUIRE(r2.ru_minflt - r1.ru_minflt == 2);

	/* 内核 copy_to_user 跨页写入尚未映射的第 4、5 页，计入当前线程次缺页。 */
	REQUIRE(read(pfd[0], mem + 5 * PAGE_BYTES - 4, 8) == 8);
	REQUIRE(!memcmp(mem + 5 * PAGE_BYTES - 4, "abcdefgh", 8));
	REQUIRE(getrusage(RUSAGE_SELF, &r3) == 0);
	REQUIRE(r3.ru_minflt - r2.ru_minflt == 2);

	/* 再次向已映射页读取不增加缺页计数，且 RUSAGE_THREAD 与单线程进程一致。 */
	REQUIRE(write(pfd[1], "1234", 4) == 4);
	REQUIRE(read(pfd[0], mem + 4 * PAGE_BYTES, 4) == 4);
	REQUIRE(getrusage(RUSAGE_THREAD, &rt) == 0);
	REQUIRE(rt.ru_minflt == r3.ru_minflt && rt.ru_majflt == 0);

	REQUIRE(close(pfd[0]) == 0 && close(pfd[1]) == 0);
	REQUIRE(munmap(mem, 6 * PAGE_BYTES) == 0);
}

static void test_fork_cow_and_children(void)
{
	struct rusage c_before, c_mid, c_after, wait_ru, p0, p1;
	int pfd[2], status = -1;
	long child_faults = -1;
	char eof_probe = 0;

	memset(&c_before, 0, sizeof(c_before));
	memset(&c_mid, 0, sizeof(c_mid));
	memset(&c_after, 0, sizeof(c_after));
	memset(&wait_ru, 0, sizeof(wait_ru));
	memset(&p0, 0, sizeof(p0));
	memset(&p1, 0, sizeof(p1));

	unsigned char *mem = mmap(NULL, 4 * PAGE_BYTES, PROT_READ | PROT_WRITE,
				  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	REQUIRE(mem != MAP_FAILED);
	for (size_t i = 0; i < 4; i++)
		mem[i * PAGE_BYTES] = (unsigned char)(0x10 + i);
	volatile unsigned char *vmem = mem;

	REQUIRE(pipe(pfd) == 0);
	REQUIRE(getrusage(RUSAGE_CHILDREN, &c_before) == 0);

	pid_t pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		struct rusage b0, b1, b2, child_children;

		memset(&b0, 0, sizeof(b0));
		memset(&b1, 0, sizeof(b1));
		memset(&b2, 0, sizeof(b2));
		memset(&child_children, 0xff, sizeof(child_children));
		close(pfd[0]);

		/* fork 出的新进程自身与子统计均从零开始（仅含返回后自身栈的 COW）。 */
		REQUIRE(getrusage(RUSAGE_CHILDREN, &child_children) == 0);
		REQUIRE(child_children.ru_minflt == 0 && child_children.ru_majflt == 0);

		REQUIRE(getrusage(RUSAGE_SELF, &b0) == 0);
		unsigned int sum = 0;
		for (size_t i = 0; i < 4; i++)
			sum += vmem[i * PAGE_BYTES];
		REQUIRE(sum == 0x10 + 0x11 + 0x12 + 0x13);
		REQUIRE(getrusage(RUSAGE_SELF, &b1) == 0);
		REQUIRE(b1.ru_minflt == b0.ru_minflt);

		/* 写入其中 3 张共享页，各触发一次 COW 次缺页。 */
		for (size_t i = 0; i < 3; i++)
			vmem[i * PAGE_BYTES] = (unsigned char)(0x80 + i);
		REQUIRE(getrusage(RUSAGE_SELF, &b2) == 0);
		REQUIRE(b2.ru_minflt - b1.ru_minflt == 3);

		/* 再次写私有副本不再触发缺页。 */
		for (size_t i = 0; i < 3; i++)
			vmem[i * PAGE_BYTES] = (unsigned char)(0x90 + i);
		REQUIRE(getrusage(RUSAGE_THREAD, &b1) == 0);
		REQUIRE(b1.ru_minflt == b2.ru_minflt);

		long reported = b1.ru_minflt;
		REQUIRE(write(pfd[1], &reported, sizeof(reported)) == (ssize_t)sizeof(reported));
		_exit(0);
	}

	REQUIRE(close(pfd[1]) == 0);
	REQUIRE(read(pfd[0], &child_faults, sizeof(child_faults)) == (ssize_t)sizeof(child_faults));
	/* 读到 EOF 说明子进程已在退出路径关闭管道写端，但尚未被 wait4 回收。 */
	REQUIRE(read(pfd[0], &eof_probe, 1) == 0);
	REQUIRE(close(pfd[0]) == 0);

	REQUIRE(getrusage(RUSAGE_CHILDREN, &c_mid) == 0);
	REQUIRE(c_mid.ru_minflt == c_before.ru_minflt);

	REQUIRE(wait4(pid, &status, 0, &wait_ru) == pid);
	REQUIRE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	REQUIRE(child_faults >= 3 && wait_ru.ru_minflt == child_faults && wait_ru.ru_majflt == 0);

	REQUIRE(getrusage(RUSAGE_CHILDREN, &c_after) == 0);
	REQUIRE(c_after.ru_minflt - c_before.ru_minflt == wait_ru.ru_minflt);

	/* 父进程写入全部 4 张 COW 页（3 张复用、1 张复制）均计入父进程次缺页。 */
	REQUIRE(getrusage(RUSAGE_SELF, &p0) == 0);
	for (size_t i = 0; i < 4; i++)
		vmem[i * PAGE_BYTES] = (unsigned char)(0x40 + i);
	REQUIRE(getrusage(RUSAGE_SELF, &p1) == 0);
	REQUIRE(p1.ru_minflt - p0.ru_minflt == 4);
	REQUIRE(munmap(mem, 4 * PAGE_BYTES) == 0);

	/* 致命缺页（SIGSEGV）不应计入次缺页或主缺页。 */
	pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		struct rusage s0;
		long baseline;

		memset(&s0, 0, sizeof(s0));
		REQUIRE(getrusage(RUSAGE_SELF, &s0) == 0);
		baseline = s0.ru_minflt;
		(void)baseline;
		*(volatile unsigned char *)0 = 1;
		_exit(0);
	}
	memset(&wait_ru, 0, sizeof(wait_ru));
	REQUIRE(wait4(pid, &status, 0, &wait_ru) == pid);
	REQUIRE(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
	REQUIRE(wait_ru.ru_minflt <= 1 && wait_ru.ru_majflt == 0);
}

static void touch_anon_pages(size_t count)
{
	unsigned char *mem = mmap(NULL, count * PAGE_BYTES, PROT_READ | PROT_WRITE,
				  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	REQUIRE(mem != MAP_FAILED);
	volatile unsigned char *vmem = mem;
	for (size_t i = 0; i < count; i++)
		vmem[i * PAGE_BYTES] = (unsigned char)(i + 1);
	REQUIRE(munmap(mem, count * PAGE_BYTES) == 0);
}

static void test_mm_usage(void)
{
	struct rusage before, pending, after, one;
	int status;

	REQUIRE(getrusage(RUSAGE_CHILDREN, &before) == 0);
	pid_t pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		struct rusage self;

		REQUIRE(getrusage(RUSAGE_SELF, &self) == 0);
		REQUIRE(self.ru_mm_dup.elapsed_ns > 0 && self.ru_mm_destroy.elapsed_ns == 0);
		struct rusage thread;
		REQUIRE(getrusage(RUSAGE_THREAD, &thread) == 0);
		REQUIRE(thread.ru_mm_dup.elapsed_ns == self.ru_mm_dup.elapsed_ns);
		_exit(17);
	}
	REQUIRE(getrusage(RUSAGE_CHILDREN, &pending) == 0);
	REQUIRE(!memcmp(&before.ru_mm_dup, &pending.ru_mm_dup, sizeof(before.ru_mm_dup)));
	REQUIRE(!memcmp(&before.ru_mm_destroy, &pending.ru_mm_destroy, sizeof(before.ru_mm_destroy)));
	REQUIRE(wait4(pid, &status, 0, &one) == pid && WEXITSTATUS(status) == 17);
	REQUIRE(getrusage(RUSAGE_CHILDREN, &after) == 0);
	REQUIRE(one.ru_mm_dup.elapsed_ns > 0 && one.ru_mm_destroy.elapsed_ns > 0);
	REQUIRE(after.ru_mm_dup.elapsed_ns - before.ru_mm_dup.elapsed_ns == one.ru_mm_dup.elapsed_ns);
	REQUIRE(after.ru_mm_destroy.elapsed_ns - before.ru_mm_destroy.elapsed_ns ==
		one.ru_mm_destroy.elapsed_ns);
	REQUIRE(after.ru_mm_dup.refs - before.ru_mm_dup.refs == one.ru_mm_dup.refs);
	REQUIRE(after.ru_mm_destroy.refs - before.ru_mm_destroy.refs == one.ru_mm_destroy.refs);
}

static void test_grandchild_and_execve(void)
{
	const char *self_path = "/test/rusage";
	struct rusage c0, c1, wru;
	int status = -1;

	memset(&c0, 0, sizeof(c0));
	memset(&c1, 0, sizeof(c1));
	memset(&wru, 0, sizeof(wru));

	/* 子进程已 wait 回收的孙进程资源应递归汇总到父进程的 RUSAGE_CHILDREN。 */
	REQUIRE(getrusage(RUSAGE_CHILDREN, &c0) == 0);
	pid_t child = fork();
	REQUIRE(child >= 0);
	if (!child) {
		pid_t grand = fork();
		REQUIRE(grand >= 0);
		if (!grand) {
			touch_anon_pages(5);
			_exit(0);
		}
		int gstatus = -1;
		struct rusage gc_ru;
		memset(&gc_ru, 0, sizeof(gc_ru));
		REQUIRE(waitpid(grand, &gstatus, 0) == grand && gstatus == 0);
		REQUIRE(getrusage(RUSAGE_CHILDREN, &gc_ru) == 0 && gc_ru.ru_minflt >= 5);
		touch_anon_pages(4);
		_exit(0);
	}
	REQUIRE(wait4(child, &status, 0, &wru) == child && status == 0);
	REQUIRE(wru.ru_minflt >= 9 && wru.ru_majflt == 0);
	REQUIRE(getrusage(RUSAGE_CHILDREN, &c1) == 0);
	REQUIRE(c1.ru_minflt - c0.ru_minflt == wru.ru_minflt);

	/* execve 替换地址空间后保留同一任务的累计缺页统计。 */
	child = fork();
	REQUIRE(child >= 0);
	if (!child) {
		struct rusage before_exec;
		char arg[32];

		memset(&before_exec, 0, sizeof(before_exec));
		touch_anon_pages(6);
		REQUIRE(getrusage(RUSAGE_SELF, &before_exec) == 0 && before_exec.ru_minflt >= 6);
		REQUIRE(snprintf(arg, sizeof(arg), "%ld", before_exec.ru_minflt) > 0);
		char *argv[] = { (char *)self_path, "--after-exec", arg, NULL };
		execve(self_path, argv, NULL);
		_exit(127);
	}
	memset(&wru, 0, sizeof(wru));
	REQUIRE(wait4(child, &status, 0, &wru) == child && status == 0);
	REQUIRE(wru.ru_minflt >= 8);
}

static void test_csw_and_cputime(void)
{
	const struct timespec sleep_req = { .tv_nsec = 15000000L };
	struct rusage r0, r1;

	memset(&r0, 0, sizeof(r0));
	memset(&r1, 0, sizeof(r1));

	REQUIRE(getrusage(RUSAGE_SELF, &r0) == 0);
	REQUIRE(nanosleep(&sleep_req, NULL) == 0);
	REQUIRE(getrusage(RUSAGE_SELF, &r1) == 0);
	REQUIRE(r1.ru_nvcsw > r0.ru_nvcsw);

	int64_t cpu0 = timeval_usec(&r1.ru_utime) + timeval_usec(&r1.ru_stime);
	int64_t cpu1 = cpu0;
	uint64_t start = clock_ns();

	while (cpu1 == cpu0 && clock_ns() - start < 250000000ULL) {
		for (volatile unsigned int spin = 0; spin < 4096; spin++)
			;
		REQUIRE(getrusage(RUSAGE_SELF, &r1) == 0);
		cpu1 = timeval_usec(&r1.ru_utime) + timeval_usec(&r1.ru_stime);
	}
	REQUIRE(cpu1 > cpu0);
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "--after-exec")) {
		struct rusage self_ru, thread_ru, after_touch;
		char *end = NULL;
		long prev = strtol(argv[2], &end, 10);

		memset(&self_ru, 0, sizeof(self_ru));
		memset(&thread_ru, 0, sizeof(thread_ru));
		memset(&after_touch, 0, sizeof(after_touch));
		REQUIRE(end && *end == '\0' && prev >= 6);
		REQUIRE(getrusage(RUSAGE_SELF, &self_ru) == 0);
		REQUIRE(getrusage(RUSAGE_THREAD, &thread_ru) == 0);
		REQUIRE(self_ru.ru_minflt >= prev && thread_ru.ru_minflt == self_ru.ru_minflt);
		touch_anon_pages(2);
		REQUIRE(getrusage(RUSAGE_SELF, &after_touch) == 0);
		REQUIRE(after_touch.ru_minflt - self_ru.ru_minflt == 2);
		return 0;
	}

	test_errors_and_abi();
	test_demand_and_uaccess_faults();
	test_fork_cow_and_children();
	test_grandchild_and_execve();
	test_csw_and_cputime();
	test_mm_usage();
	return 0;
}
