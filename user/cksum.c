#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static uint32_t crc_table[256];

static void init_crc_table(void)
{
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i << 24;

		for (int bit = 0; bit < 8; bit++)
			c = (c & 0x80000000U) ? ((c << 1) ^ 0x04c11db7U) : (c << 1);
		crc_table[i] = c;
	}
}

static int cksum_fd(const char *prog, int fd, const char *name)
{
	unsigned char buf[BUFSIZ];
	uint32_t crc = 0;
	size_t total = 0;
	ssize_t n;

	for (;;) {
		n = read(fd, buf, sizeof(buf));
		if (n < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "%s: read %s: %s\n", prog,
				name ? name : "<stdin>", strerror(errno));
			return 1;
		}
		if (n == 0)
			break;
		for (ssize_t i = 0; i < n; i++)
			crc = (crc << 8) ^ crc_table[(crc >> 24) ^ buf[i]];
		total += (size_t)n;
	}

	for (size_t len = total; len; len >>= 8)
		crc = (crc << 8) ^ crc_table[(crc >> 24) ^ (len & 0xffU)];

	printf("%" PRIu32 " %zu", ~crc, total);
	if (name) {
		putchar(' ');
		fputs(name, stdout);
	}
	putchar('\n');
	return 0;
}

int main(int argc, char *argv[])
{
	const char *prog = argc > 0 && argv[0] ? argv[0] : "cksum";
	int argi = 1;
	int status = 0;

	while (argi < argc && argv[argi][0] == '-' && argv[argi][1] != '\0') {
		if (!strcmp(argv[argi], "--")) {
			argi++;
			break;
		}
		fprintf(stderr, "usage: %s [file ...]\n", prog);
		return 1;
	}

	init_crc_table();

	if (argi == argc) {
		status |= cksum_fd(prog, STDIN_FILENO, NULL);
	} else {
		for (; argi < argc; argi++) {
			const char *path = argv[argi];
			int fd;

			if (!strcmp(path, "-")) {
				status |= cksum_fd(prog, STDIN_FILENO, "<stdin>");
				continue;
			}
			fd = open(path, O_RDONLY);
			if (fd < 0) {
				fprintf(stderr, "%s: open %s: %s\n", prog, path, strerror(errno));
				status = 1;
				continue;
			}
			status |= cksum_fd(prog, fd, path);
			close(fd);
		}
	}

	fflush(stdout);
	if (ferror(stdout)) {
		fprintf(stderr, "%s: ferror <stdout>: %s\n", prog, strerror(errno));
		status = 1;
	}
	if (fclose(stdout) == EOF && !status) {
		fprintf(stderr, "%s: fclose <stdout>: %s\n", prog, strerror(errno));
		status = 1;
	}
	return status;
}
