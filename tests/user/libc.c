#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <libgen.h>
#include <limits.h>
#include <regex.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/queue.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define REQUIRE(cond) do { \
	if (!(cond)) { \
		int _cfd = open("/dev/console", O_WRONLY); \
		if (_cfd >= 0) { \
			dprintf(_cfd, "libc fail line %d errno=%d\n", __LINE__, errno); \
			close(_cfd); \
		} \
		_exit(__LINE__ & 0x7f ? (__LINE__ & 0x7f) : 1); \
	} \
} while (0)

static const char *atexit_path;

static void atexit_first(void)
{
	FILE *f = fopen(atexit_path, "a");

	if (f) {
		fputs("first;", f);
		fclose(f);
	}
}

static void atexit_second(void)
{
	FILE *f = fopen(atexit_path, "a");

	if (f) {
		fputs("second;", f);
		fclose(f);
	}
}

static void test_stdio_streams(void)
{
	/* 无效模式与不存在文件 */
	errno = 0;
	REQUIRE(fopen("/tmp/libc-missing", "r") == NULL && errno == ENOENT);
	errno = 0;
	REQUIRE(fopen("/tmp/libc-badmode", "z") == NULL && errno == EINVAL);

	/* 缓冲写、定位、读写切换、ungetc、rewind */
	FILE *fp = fopen("/tmp/libc-rw", "w+");
	REQUIRE(fp != NULL && fileno(fp) >= 0);
	REQUIRE(fwrite("hello world", 1, 11, fp) == 11);
	REQUIRE(ftell(fp) == 11);
	REQUIRE(fseek(fp, 6, SEEK_SET) == 0 && ftell(fp) == 6);
	char buf[32] = { 0 };
	REQUIRE(fread(buf, 1, 5, fp) == 5 && !memcmp(buf, "world", 5));
	REQUIRE(fgetc(fp) == EOF && feof(fp) && !ferror(fp));

	/* ungetc 清除 EOF、修正 ftell，并允许继续读出 */
	REQUIRE(ungetc('!', fp) == '!' && !feof(fp));
	REQUIRE(ftell(fp) == 10);
	REQUIRE(fgetc(fp) == '!' && ftell(fp) == 11);
	REQUIRE(ungetc('X', fp) == 'X' && fseek(fp, 0, SEEK_SET) == 0);
	REQUIRE(fgetc(fp) == 'h' && ungetc('H', fp) == 'H' && fgetc(fp) == 'H');

	/* 从读切到写，再切回读 */
	REQUIRE(fseek(fp, 6, SEEK_SET) == 0);
	REQUIRE(fputs("minux", fp) != EOF);
	REQUIRE(fflush(fp) == 0);
	rewind(fp);
	memset(buf, 0, sizeof(buf));
	REQUIRE(fread(buf, 1, sizeof(buf), fp) == 11 && !memcmp(buf, "hello minux", 11));
	REQUIRE(fclose(fp) == 0);

	/* 追加模式与自定义 setvbuf */
	char custom_buf[64];
	fp = fopen("/tmp/libc-rw", "a+");
	REQUIRE(fp != NULL);
	REQUIRE(setvbuf(fp, custom_buf, _IOFBF, sizeof(custom_buf)) == 0);
	REQUIRE(fputs("!\n", fp) != EOF);
	REQUIRE(ftell(fp) == 13);
	REQUIRE(fflush(fp) == 0);
	REQUIRE(fseek(fp, 0, SEEK_SET) == 0);
	memset(buf, 0, sizeof(buf));
	REQUIRE(fgets(buf, sizeof(buf), fp) == buf && !strcmp(buf, "hello minux!\n"));
	REQUIRE(fgets(buf, sizeof(buf), fp) == NULL && feof(fp));
	clearerr(fp);
	REQUIRE(!feof(fp) && !ferror(fp));
	REQUIRE(fclose(fp) == 0);

	/* freopen 复用流对象 */
	fp = fopen("/tmp/libc-rw", "r");
	REQUIRE(fp != NULL);
	REQUIRE(freopen("/tmp/libc-reopen", "w+", fp) == fp);
	REQUIRE(fputs("line1\nline2", fp) != EOF);
	rewind(fp);
	char short_line[5];
	REQUIRE(fgets(short_line, sizeof(short_line), fp) == short_line && !strcmp(short_line, "line"));
	REQUIRE(fgets(short_line, sizeof(short_line), fp) == short_line && !strcmp(short_line, "1\n"));
	REQUIRE(fgets(short_line, sizeof(short_line), fp) == short_line && !strcmp(short_line, "line"));
	REQUIRE(fgets(short_line, sizeof(short_line), fp) == short_line && !strcmp(short_line, "2"));
	REQUIRE(fclose(fp) == 0);

	/* getline / getdelim：跨 BUFSIZ 长行、空行、内嵌 NUL、无尾换行 */
	fp = fopen("/tmp/libc-lines", "w+");
	REQUIRE(fp != NULL);
	const size_t long_len = BUFSIZ + 1234;
	char *expected_long = malloc(long_len + 2);
	REQUIRE(expected_long != NULL);
	for (size_t i = 0; i < long_len; i++)
		expected_long[i] = (char)('a' + (i % 26));
	expected_long[long_len] = '\n';
	expected_long[long_len + 1] = '\0';
	REQUIRE(fwrite(expected_long, 1, long_len + 1, fp) == long_len + 1);
	REQUIRE(fwrite("\n", 1, 1, fp) == 1);
	const char nul_line[] = { 'A', '\0', 'B', '\n' };
	REQUIRE(fwrite(nul_line, 1, sizeof(nul_line), fp) == sizeof(nul_line));
	REQUIRE(fwrite("tail-no-nl", 1, 10, fp) == 10);
	rewind(fp);

	char *line = NULL;
	size_t cap = 0;
	ssize_t n = getline(&line, &cap, fp);
	REQUIRE(n == (ssize_t)(long_len + 1) && cap > long_len + 1);
	REQUIRE(!memcmp(line, expected_long, long_len + 1) && line[n] == '\0');

	n = getline(&line, &cap, fp);
	REQUIRE(n == 1 && line[0] == '\n' && line[1] == '\0');

	n = getline(&line, &cap, fp);
	REQUIRE(n == 4 && !memcmp(line, nul_line, 4) && line[4] == '\0');

	n = getline(&line, &cap, fp);
	REQUIRE(n == 10 && !strcmp(line, "tail-no-nl"));

	n = getline(&line, &cap, fp);
	REQUIRE(n == -1 && feof(fp));

	/* getdelim 自定义分隔符 + ungetc 交互 */
	rewind(fp);
	REQUIRE(ungetc('Z', fp) == 'Z');
	n = getdelim(&line, &cap, '\n', fp);
	REQUIRE(n == (ssize_t)(long_len + 2) && line[0] == 'Z' &&
		!memcmp(line + 1, expected_long, long_len + 1));

	free(line);
	free(expected_long);
	REQUIRE(fclose(fp) == 0);

	/* 管道 + fdopen + fflush(input) 不因 ESPIPE 失败 */
	int pfd[2];
	REQUIRE(pipe(pfd) == 0);
	FILE *pw = fdopen(pfd[1], "w");
	FILE *pr = fdopen(pfd[0], "r");
	REQUIRE(pw != NULL && pr != NULL);
	REQUIRE(fputs("pipe-msg\n", pw) != EOF && fflush(pw) == 0);
	REQUIRE(fclose(pw) == 0);
	memset(buf, 0, sizeof(buf));
	REQUIRE(fgets(buf, sizeof(buf), pr) == buf && !strcmp(buf, "pipe-msg\n"));
	errno = 0;
	REQUIRE(fflush(pr) == 0 && errno == 0);
	REQUIRE(fclose(pr) == 0);

	/* exit() 与 atexit() 自动刷新缓冲流（不手动 fflush/fclose） */
	const char *flush_path = "/tmp/libc-exit-flush";
	pid_t pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		FILE *ef = fopen(flush_path, "w");
		REQUIRE(ef != NULL);
		REQUIRE(fputs("buffered-before-exit;", ef) != EOF);
		atexit_path = "/tmp/libc-atexit";
		REQUIRE(atexit(atexit_first) == 0);
		REQUIRE(atexit(atexit_second) == 0);
		exit(0);
	}
	int status = -1;
	REQUIRE(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);

	int fd = open(flush_path, O_RDONLY);
	REQUIRE(fd >= 0);
	memset(buf, 0, sizeof(buf));
	REQUIRE(read(fd, buf, sizeof(buf)) == 21 && !strcmp(buf, "buffered-before-exit;"));
	REQUIRE(close(fd) == 0);

	fd = open("/tmp/libc-atexit", O_RDONLY);
	REQUIRE(fd >= 0);
	memset(buf, 0, sizeof(buf));
	REQUIRE(read(fd, buf, sizeof(buf)) == 13 && !strcmp(buf, "second;first;"));
	REQUIRE(close(fd) == 0);

	REQUIRE(unlink("/tmp/libc-rw") == 0);
	REQUIRE(unlink("/tmp/libc-reopen") == 0);
	REQUIRE(unlink("/tmp/libc-lines") == 0);
	REQUIRE(unlink(flush_path) == 0);
	REQUIRE(unlink("/tmp/libc-atexit") == 0);
}

static void test_file_status_flags(void)
{
	const char *path = "/tmp/libc-fcntl";
	char buf[2];
	int fds[2], status;
	int fd = open(path, O_CREAT | O_TRUNC | O_RDWR | O_APPEND, 0644);

	REQUIRE(fd >= 0 && fcntl(fd, F_GETFL) == (O_RDWR | O_APPEND));
	REQUIRE(fcntl(-1, F_GETFL) == -1 && errno == EBADF);
	REQUIRE(fcntl(fd, -1) == -1 && errno == EINVAL);
	REQUIRE(dup3(fd, 63, 0) == 63);
	int alias = 63;
	int independent = open(path, O_RDONLY);
	REQUIRE(independent >= 0);

	REQUIRE(fcntl(alias, F_SETFL, O_WRONLY | O_CREAT | O_APPEND | O_NONBLOCK) == 0);
	REQUIRE(fcntl(fd, F_GETFL) == (O_RDWR | O_APPEND | O_NONBLOCK));
	REQUIRE(fcntl(independent, F_GETFL) == O_RDONLY);
	REQUIRE(write(fd, "A", 1) == 1 && lseek(alias, 0, SEEK_SET) == 0);
	REQUIRE(write(alias, "B", 1) == 1 && lseek(fd, 0, SEEK_CUR) == 2);

	pid_t pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		REQUIRE(fcntl(alias, F_GETFL) == (O_RDWR | O_APPEND | O_NONBLOCK));
		REQUIRE(fcntl(alias, F_SETFL, 0) == 0);
		_exit(0);
	}
	REQUIRE(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
	REQUIRE(fcntl(fd, F_GETFL) == O_RDWR);
	REQUIRE(lseek(fd, 0, SEEK_SET) == 0 && write(fd, "C", 1) == 1);
	REQUIRE(read(independent, buf, sizeof(buf)) == sizeof(buf) && !memcmp(buf, "CB", 2));
	REQUIRE(read(independent, buf, 1) == 0);
	REQUIRE(close(independent) == 0 && close(alias) == 0 && close(fd) == 0);
	REQUIRE(unlink(path) == 0);

	REQUIRE(pipe2(fds, O_NONBLOCK) == 0);
	REQUIRE(fcntl(fds[0], F_GETFL) == (O_RDONLY | O_NONBLOCK));
	REQUIRE(fcntl(fds[1], F_GETFL) == (O_WRONLY | O_NONBLOCK));
	REQUIRE(fcntl(fds[1], F_SETFL, 0) == 0);
	REQUIRE(fcntl(fds[1], F_GETFL) == O_WRONLY);
	REQUIRE(read(fds[0], buf, 1) == -1 && errno == EAGAIN);
	REQUIRE(close(fds[0]) == 0 && close(fds[1]) == 0);

	int tty = open("/dev/console", O_RDONLY | O_NONBLOCK);
	REQUIRE(tty >= 0 && fcntl(tty, F_GETFL) == (O_RDONLY | O_NONBLOCK));
	REQUIRE(read(tty, buf, 1) == -1 && errno == EAGAIN);
	REQUIRE(close(tty) == 0);
}

static void test_shared_fd_across_exec(void)
{
	const char *path = "/tmp/libc-shared-fd";
	char fd_arg[16];
	char ch = 0;
	int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0600);

	REQUIRE(fd >= 0 && write(fd, "abc", 3) == 3 && close(fd) == 0);
	int shared = open(path, O_RDONLY);
	int independent = open(path, O_RDONLY);
	REQUIRE(shared >= 0 && independent >= 0);
	REQUIRE(read(shared, &ch, 1) == 1 && ch == 'a');
	REQUIRE(read(independent, &ch, 1) == 1 && ch == 'a');
	REQUIRE(close(independent) == 0);

	REQUIRE(snprintf(fd_arg, sizeof(fd_arg), "%d", shared) > 0);
	pid_t pid = fork();
	REQUIRE(pid >= 0);
	if (!pid) {
		char *child_argv[] = { "/test/libc", "--read-fd", fd_arg, NULL };

		execve(child_argv[0], child_argv, NULL);
		_exit(127);
	}
	int status = -1;
	REQUIRE(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
	REQUIRE(read(shared, &ch, 1) == 1 && ch == 'c');
	REQUIRE(read(shared, &ch, 1) == 0);
	REQUIRE(close(shared) == 0 && unlink(path) == 0);
}

static void test_formatting(void)
{
	char buf[128];

	REQUIRE(snprintf(buf, sizeof(buf), "%d %i %+d % d", -42, 7, 5, 5) == 11);
	REQUIRE(!strcmp(buf, "-42 7 +5  5"));

	REQUIRE(snprintf(buf, sizeof(buf), "%05d %-5d %.0d %#.0o", -7, 12, 0, 0) == 14);
	REQUIRE(!strcmp(buf, "-0007 12     0"));

	REQUIRE(snprintf(buf, sizeof(buf), "%x %#x %#X %o %#o", 255U, 255U, 255U, 64U, 64U) == 21);
	REQUIRE(!strcmp(buf, "ff 0xff 0XFF 100 0100"));

	REQUIRE(snprintf(buf, sizeof(buf), "%lld %" PRIu64 " %zu", LLONG_MIN,
			 (uint64_t)12345678901234ULL, (size_t)99) > 0);
	REQUIRE(!strcmp(buf, "-9223372036854775808 12345678901234 99"));

	const char slice[4] = { 'a', 'b', 'c', 'd' };
	const char *volatile null_str = NULL;
	REQUIRE(snprintf(buf, sizeof(buf), "[%*.*s][%-3c][%s][%%]", 5, 2, slice, 'k',
			 null_str) == 23);
	REQUIRE(!strcmp(buf, "[   ab][k  ][(null)][%]"));

	/* 截断与 size == 0 长度预估 */
	REQUIRE(snprintf(NULL, 0, "hello %d", 12345) == 11);
	REQUIRE(snprintf(buf, 6, "hello %d", 12345) == 11 && !strcmp(buf, "hello"));

	/* 指针格式化 */
	REQUIRE(snprintf(buf, sizeof(buf), "%p", (void *)0x12abUL) == 6 && !strcmp(buf, "0x12ab"));
}

static int cmp_ints(const void *a, const void *b)
{
	int ia = *(const int *)a;
	int ib = *(const int *)b;

	return (ia > ib) - (ia < ib);
}

struct sl_item {
	int val;
	SLIST_ENTRY(sl_item) next;
};

struct tq_item {
	int val;
	TAILQ_ENTRY(tq_item) entries;
};

static void test_helpers(void)
{
	char *end = NULL;

	/* strtol / strtoll / strtoul / strtoull */
	errno = 0;
	REQUIRE(strtol("  -0x1f!", &end, 0) == -31 && *end == '!' && errno == 0);
	REQUIRE(strtol("077", &end, 0) == 63 && *end == '\0');
	REQUIRE(strtol("0xZ", &end, 16) == 0 && *end == 'x');
	REQUIRE(strtol("zz", &end, 36) == 35 * 36 + 35 && *end == '\0');

	const char *nodig = "  +abc";
	errno = 0;
	REQUIRE(strtol(nodig, &end, 10) == 0 && end == nodig && errno == 0);

	errno = 0;
	REQUIRE(strtol("10", &end, 1) == 0 && errno == EINVAL);

	errno = 0;
	REQUIRE(strtoll("9223372036854775808x", &end, 10) == LLONG_MAX &&
		errno == ERANGE && *end == 'x');
	errno = 0;
	REQUIRE(strtoll("-9223372036854775808", &end, 10) == LLONG_MIN &&
		errno == 0 && *end == '\0');
	errno = 0;
	REQUIRE(strtoll("-9223372036854775809", &end, 10) == LLONG_MIN && errno == ERANGE);
	errno = 0;
	REQUIRE(strtoull("18446744073709551615", &end, 10) == ULLONG_MAX && errno == 0);
	errno = 0;
	REQUIRE(strtoull("18446744073709551616", &end, 10) == ULLONG_MAX && errno == ERANGE);
	errno = 0;
	REQUIRE(strtoul("-1", &end, 10) == ULONG_MAX && errno == 0);
	REQUIRE(atoi(" -123") == -123 && abs(-7) == 7 && llabs(-9LL) == 9LL);

	/* string.h & ctype.h */
	char sbuf[16];
	REQUIRE(strlcpy(sbuf, "hello", sizeof(sbuf)) == 5 && !strcmp(sbuf, "hello"));
	REQUIRE(strlcat(sbuf, " world!", sizeof(sbuf)) == 12 && !strcmp(sbuf, "hello world!"));
	REQUIRE(strlcpy(sbuf, "0123456789abcdef", 6) == 16 && !strcmp(sbuf, "01234"));
	REQUIRE(strcasecmp("AbC", "aBc") == 0 && strncasecmp("AbCd", "aBcx", 3) == 0);
	REQUIRE(!strcmp(strstr("foobarbaz", "bar"), "barbaz"));
	REQUIRE(!strcmp(strcasestr("FooBarBaz", "bar"), "BarBaz"));
	REQUIRE(strspn("aaabbc", "ab") == 5 && strcspn("hello,world", ",;") == 5);
	REQUIRE(!strcmp(strpbrk("abc123", "0123456789"), "123"));
	REQUIRE(!memcmp(memrchr("abca", 'a', 4), "a", 1));
	REQUIRE(memmem("ab\0cd", 5, "\0c", 2) != NULL);

	char tokbuf[] = ",,one,two,,three";
	char *save = NULL;
	REQUIRE(!strcmp(strtok_r(tokbuf, ",", &save), "one"));
	REQUIRE(!strcmp(strtok_r(NULL, ",", &save), "two"));
	REQUIRE(!strcmp(strtok_r(NULL, ",", &save), "three"));
	REQUIRE(strtok_r(NULL, ",", &save) == NULL);

	char *dup = strndup("abcdef", 3);
	REQUIRE(dup != NULL && !strcmp(dup, "abc"));
	free(dup);

	REQUIRE(isalpha('A') && islower('z') && isupper('Z') && isdigit('9') && isxdigit('f'));
	REQUIRE(isspace('\n') && isblank('\t') && ispunct('!') && iscntrl('\0') && !isprint('\n'));
	REQUIRE(!isalpha(EOF) && tolower('G') == 'g' && toupper('g') == 'G');

	/* libgen.h */
	char p1[] = "/usr/bin/";
	char p2[] = "/usr/bin/";
	char p3[] = "///";
	char p4[] = "single";
	char p5[] = "/top";
	REQUIRE(!strcmp(basename(p1), "bin"));
	REQUIRE(!strcmp(dirname(p2), "/usr"));
	REQUIRE(!strcmp(basename(p3), "/") && !strcmp(dirname(p3), "/"));
	REQUIRE(!strcmp(basename(p4), "single") && !strcmp(dirname(p4), "."));
	REQUIRE(!strcmp(dirname(p5), "/"));
	REQUIRE(!strcmp(basename(NULL), ".") && !strcmp(dirname(NULL), "."));

	/* sys/queue.h */
	SLIST_HEAD(sl_head, sl_item) sl = SLIST_HEAD_INITIALIZER(sl);
	struct sl_item s1 = { .val = 1 }, s2 = { .val = 2 };
	SLIST_INSERT_HEAD(&sl, &s1, next);
	SLIST_INSERT_HEAD(&sl, &s2, next);
	REQUIRE(SLIST_FIRST(&sl)->val == 2);
	SLIST_REMOVE(&sl, &s1, sl_item, next);
	REQUIRE(SLIST_NEXT(SLIST_FIRST(&sl), next) == NULL);

	TAILQ_HEAD(tq_head, tq_item) tq = TAILQ_HEAD_INITIALIZER(tq);
	struct tq_item t1 = { .val = 10 }, t2 = { .val = 20 }, t3 = { .val = 30 };
	TAILQ_INSERT_TAIL(&tq, &t1, entries);
	TAILQ_INSERT_TAIL(&tq, &t2, entries);
	TAILQ_INSERT_TAIL(&tq, &t3, entries);
	TAILQ_REMOVE(&tq, &t2, entries);
	int sum = 0;
	struct tq_item *it;
	TAILQ_FOREACH(it, &tq, entries)
		sum += it->val;
	REQUIRE(sum == 40);

	/* qsort / bsearch / calloc */
	int arr[] = { 9, -3, 4, 4, 0, 12, -8, 1 };
	size_t n = sizeof(arr) / sizeof(arr[0]);
	qsort(arr, n, sizeof(arr[0]), cmp_ints);
	for (size_t i = 1; i < n; i++)
		REQUIRE(arr[i - 1] <= arr[i]);
	int key = 4, miss = 5;
	int *found = bsearch(&key, arr, n, sizeof(arr[0]), cmp_ints);
	REQUIRE(found != NULL && *found == 4);
	REQUIRE(bsearch(&miss, arr, n, sizeof(arr[0]), cmp_ints) == NULL);

	unsigned char *zeros = calloc(16, 8);
	REQUIRE(zeros != NULL);
	for (size_t i = 0; i < 128; i++)
		REQUIRE(zeros[i] == 0);
	free(zeros);
	REQUIRE(calloc(SIZE_MAX, 2) == NULL && errno == ENOMEM);

	/* umask / chmod / fchmod / access / dup2 */
	REQUIRE(umask(0077) == 0022 && umask(0022) == 0077);
	int fd = open("/tmp/libc-perm", O_CREAT | O_RDWR, 0644);
	REQUIRE(fd >= 0);
	REQUIRE(access("/tmp/libc-perm", F_OK | R_OK | W_OK) == 0);
	REQUIRE(chmod("/tmp/libc-perm", 0600) == 0 && fchmod(fd, 0644) == 0);
	REQUIRE(chmod("/tmp/libc-missing-file", 0600) == -1 && errno == ENOENT);
	REQUIRE(access("/tmp/libc-missing-file", F_OK) == -1 && errno == ENOENT);
	REQUIRE(dup2(fd, fd) == fd);
	REQUIRE(dup2(99, 99) == -1 && errno == EBADF);
	int fd2 = dup2(fd, 12);
	REQUIRE(fd2 == 12 && close(fd2) == 0 && close(fd) == 0);
	REQUIRE(unlink("/tmp/libc-perm") == 0);
}

static void test_regex(void)
{
	regex_t re;
	regmatch_t pm[4];
	char errbuf[64];

	/* BRE 基础：锚点、字面 *、分组、\{m,n\} */
	REQUIRE(regcomp(&re, "^foo\\([0-9]\\{2,3\\}\\)bar$", 0) == REG_OK);
	REQUIRE(re.re_nsub == 1);
	REQUIRE(regexec(&re, "foo42bar", 2, pm, 0) == REG_OK);
	REQUIRE(pm[0].rm_so == 0 && pm[0].rm_eo == 8);
	REQUIRE(pm[1].rm_so == 3 && pm[1].rm_eo == 5);
	REQUIRE(regexec(&re, "foo1bar", 2, pm, 0) == REG_NOMATCH);
	REQUIRE(regexec(&re, "foo1234bar", 2, pm, 0) == REG_NOMATCH);
	REQUIRE(regexec(&re, "foo42bar", 2, pm, REG_NOTBOL) == REG_NOMATCH);
	REQUIRE(regexec(&re, "foo42bar", 2, pm, REG_NOTEOL) == REG_NOMATCH);
	regfree(&re);

	/* BRE 开头 * 与中间 ^/$ 按字面量匹配 */
	REQUIRE(regcomp(&re, "*a^b$", 0) == REG_OK);
	REQUIRE(regexec(&re, "*a^b", 1, pm, 0) == REG_OK && pm[0].rm_so == 0 && pm[0].rm_eo == 4);
	REQUIRE(regexec(&re, "*a^bx", 1, pm, 0) == REG_NOMATCH);
	regfree(&re);

	/* ERE：分支最左最长、+/?/{m,n}、嵌套分组 */
	REQUIRE(regcomp(&re, "a|ab", REG_EXTENDED) == REG_OK);
	REQUIRE(regexec(&re, "xab", 1, pm, 0) == REG_OK && pm[0].rm_so == 1 && pm[0].rm_eo == 3);
	regfree(&re);

	REQUIRE(regcomp(&re, "([[:alpha:]]+)=([[:xdigit:]]{2,4})", REG_EXTENDED) == REG_OK);
	REQUIRE(re.re_nsub == 2);
	REQUIRE(regexec(&re, "  key=dead!", 3, pm, 0) == REG_OK);
	REQUIRE(pm[0].rm_so == 2 && pm[0].rm_eo == 10);
	REQUIRE(pm[1].rm_so == 2 && pm[1].rm_eo == 5);
	REQUIRE(pm[2].rm_so == 6 && pm[2].rm_eo == 10);
	regfree(&re);

	/* REG_ICASE 与字符类（含首字符 ]、- 与取反） */
	REQUIRE(regcomp(&re, "[]a-c-]+", REG_EXTENDED | REG_ICASE) == REG_OK);
	REQUIRE(regexec(&re, "zz]A-cZ", 1, pm, 0) == REG_OK && pm[0].rm_so == 2 && pm[0].rm_eo == 6);
	regfree(&re);

	/* REG_NEWLINE：多行 ^/$，且 . 与 [^x] 不跨行 */
	REQUIRE(regcomp(&re, "^mid$", REG_EXTENDED | REG_NEWLINE) == REG_OK);
	REQUIRE(regexec(&re, "top\nmid\nbot", 1, pm, 0) == REG_OK &&
		pm[0].rm_so == 4 && pm[0].rm_eo == 7);
	regfree(&re);

	REQUIRE(regcomp(&re, "a.b", REG_EXTENDED | REG_NEWLINE) == REG_OK);
	REQUIRE(regexec(&re, "a\nb", 0, NULL, 0) == REG_NOMATCH);
	regfree(&re);

	REQUIRE(regcomp(&re, "[^z]+", REG_EXTENDED | REG_NEWLINE) == REG_OK);
	REQUIRE(regexec(&re, "ab\ncd", 1, pm, 0) == REG_OK && pm[0].rm_so == 0 && pm[0].rm_eo == 2);
	regfree(&re);

	/* REG_NOSUB 不覆写 pmatch */
	pm[0].rm_so = 77;
	pm[0].rm_eo = 88;
	REQUIRE(regcomp(&re, "(foo)+", REG_EXTENDED | REG_NOSUB) == REG_OK);
	REQUIRE(re.re_nsub == 0);
	REQUIRE(regexec(&re, "foofoo", 1, pm, 0) == REG_OK);
	REQUIRE(pm[0].rm_so == 77 && pm[0].rm_eo == 88);
	regfree(&re);

	/* 空模式与指数回溯免疫力 */
	REQUIRE(regcomp(&re, "", REG_EXTENDED) == REG_OK);
	REQUIRE(regexec(&re, "abc", 1, pm, 0) == REG_OK && pm[0].rm_so == 0 && pm[0].rm_eo == 0);
	regfree(&re);

	REQUIRE(regcomp(&re, "(a*)*b", REG_EXTENDED) == REG_OK);
	REQUIRE(regexec(&re, "aaaaaaaaaaaaaaaaaaaaaaaa", 0, NULL, 0) == REG_NOMATCH);
	REQUIRE(regexec(&re, "aaaaab", 1, pm, 0) == REG_OK && pm[0].rm_so == 0 && pm[0].rm_eo == 6);
	regfree(&re);

	/* 语法错误码与 regerror */
	REQUIRE(regcomp(&re, "[abc", 0) == REG_EBRACK);
	REQUIRE(regcomp(&re, "(abc", REG_EXTENDED) == REG_EPAREN);
	REQUIRE(regcomp(&re, "a{3,1}", REG_EXTENDED) == REG_BADBR);
	REQUIRE(regcomp(&re, "[z-a]", 0) == REG_ERANGE);
	REQUIRE(regcomp(&re, "[[:bogus:]]", 0) == REG_ECTYPE);
	REQUIRE(regcomp(&re, "abc\\", 0) == REG_EESCAPE);
	REQUIRE(regcomp(&re, "+abc", REG_EXTENDED) == REG_BADRPT);
	REQUIRE(regerror(REG_EBRACK, NULL, errbuf, sizeof(errbuf)) > 1 && errbuf[0] != '\0');
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "--read-fd")) {
		char *end = NULL;
		long fd = strtol(argv[2], &end, 10);
		char ch = 0;

		REQUIRE(end && *end == '\0' && fd >= 0 && fd <= INT_MAX);
		REQUIRE(read((int)fd, &ch, 1) == 1 && ch == 'b');
		return 0;
	}
	test_stdio_streams();
	test_file_status_flags();
	test_shared_fd_across_exec();
	test_formatting();
	test_helpers();
	test_regex();
	return 0;
}
