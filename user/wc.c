#include <errno.h>
#include <string.h>
#include <unistd.h>

static int fail(const char *message)
{
	write_all(STDERR_FILENO, message, strlen(message));
	return 1;
}

int main(int argc, char **argv)
{
	if (argc != 2 || strcmp(argv[1], "-l"))
		return fail("usage: wc -l\n");

	unsigned long long lines = 0;
	char input[512];
	for (;;) {
		ssize_t n = read(STDIN_FILENO, input, sizeof(input));
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return fail("wc: read failed\n");
		}
		if (!n)
			break;
		for (ssize_t i = 0; i < n; i++)
			lines += input[i] == '\n';
	}

	/* 每个计数器字节至多需要三位十进制数字，另留一个换行。 */
	char output[3 * sizeof(lines) + 1];
	char *end = output + sizeof(output);
	char *start = end;
	*--start = '\n';
	do {
		*--start = '0' + lines % 10;
		lines /= 10;
	} while (lines);
	if (write_all(STDOUT_FILENO, start, end - start) < 0)
		return fail("wc: write failed\n");
	return 0;
}
