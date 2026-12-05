#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct line_slot {
	char *data;
	size_t len;
};

static int parse_spec(const char *s, size_t *out, int *from_start)
{
	char *end = NULL;

	*from_start = 0;
	if (!s || !*s)
		return -1;
	if (*s == '+') {
		*from_start = 1;
		s++;
	} else if (*s == '-') {
		s++;
	}
	if (!isdigit((unsigned char)*s))
		return -1;
	errno = 0;
	unsigned long long v = strtoull(s, &end, 10);

	if (errno || !end || *end != '\0')
		return -1;
	*out = (size_t)v;
	return 0;
}

static int tail_from_start(const char *prog, FILE *fp, const char *name, size_t start_line)
{
	char *buf = NULL;
	size_t cap = 0;
	size_t lineno = 0;
	int status = 0;

	for (;;) {
		ssize_t n = getline(&buf, &cap, fp);

		if (n < 0) {
			if (ferror(fp)) {
				fprintf(stderr, "%s: read %s: %s\n", prog, name, strerror(errno));
				status = 1;
			}
			break;
		}
		lineno++;
		if (lineno >= start_line && fwrite(buf, 1, (size_t)n, stdout) != (size_t)n) {
			fprintf(stderr, "%s: write stdout: %s\n", prog, strerror(errno));
			status = 1;
			break;
		}
	}
	free(buf);
	return status;
}

static int tail_last_lines(const char *prog, FILE *fp, const char *name, size_t count)
{
	char *buf = NULL;
	size_t cap = 0;
	int status = 0;

	if (count == 0) {
		while (getline(&buf, &cap, fp) >= 0)
			;
		if (ferror(fp)) {
			fprintf(stderr, "%s: read %s: %s\n", prog, name, strerror(errno));
			status = 1;
		}
		free(buf);
		return status;
	}

	struct line_slot *ring = calloc(count, sizeof(*ring));

	if (!ring) {
		fprintf(stderr, "%s: %s\n", prog, strerror(ENOMEM));
		return 1;
	}

	size_t total = 0;

	for (;;) {
		ssize_t n = getline(&buf, &cap, fp);

		if (n < 0) {
			if (ferror(fp)) {
				fprintf(stderr, "%s: read %s: %s\n", prog, name, strerror(errno));
				status = 1;
			}
			break;
		}
		size_t idx = total % count;
		char *copy = malloc((size_t)n);

		if (!copy) {
			fprintf(stderr, "%s: %s\n", prog, strerror(ENOMEM));
			status = 1;
			break;
		}
		memcpy(copy, buf, (size_t)n);
		free(ring[idx].data);
		ring[idx].data = copy;
		ring[idx].len = (size_t)n;
		total++;
	}
	free(buf);

	size_t keep = total < count ? total : count;
	size_t first = total < count ? 0 : total % count;

	for (size_t i = 0; i < keep && !status; i++) {
		size_t idx = (first + i) % count;

		if (fwrite(ring[idx].data, 1, ring[idx].len, stdout) != ring[idx].len) {
			fprintf(stderr, "%s: write stdout: %s\n", prog, strerror(errno));
			status = 1;
		}
	}
	for (size_t i = 0; i < count; i++)
		free(ring[i].data);
	free(ring);
	return status;
}

int main(int argc, char *argv[])
{
	const char *prog = argc > 0 && argv[0] ? argv[0] : "tail";
	size_t lines = 10;
	int from_start = 0;
	int argi = 1;

	while (argi < argc && argv[argi][0] == '-' && argv[argi][1] != '\0') {
		if (!strcmp(argv[argi], "--")) {
			argi++;
			break;
		}
		if (isdigit((unsigned char)argv[argi][1])) {
			if (parse_spec(argv[argi] + 1, &lines, &from_start) < 0) {
				fprintf(stderr, "%s: invalid line count '%s'\n", prog, argv[argi] + 1);
				return 1;
			}
			argi++;
			continue;
		}
		if (argv[argi][1] == 'n') {
			const char *val = argv[argi][2] ? argv[argi] + 2
							: (++argi < argc ? argv[argi] : NULL);

			if (!val || parse_spec(val, &lines, &from_start) < 0) {
				fprintf(stderr, "usage: %s [-n [+]lines] [file ...]\n", prog);
				return 1;
			}
			argi++;
			continue;
		}
		fprintf(stderr, "usage: %s [-n [+]lines] [file ...]\n", prog);
		return 1;
	}

	int nfiles = argc - argi;
	int status = 0;

	if (nfiles == 0) {
		status = from_start ? tail_from_start(prog, stdin, "<stdin>", lines)
				    : tail_last_lines(prog, stdin, "<stdin>", lines);
	} else {
		int printed = 0;

		for (int i = argi; i < argc; i++) {
			const char *path = argv[i];
			FILE *fp = !strcmp(path, "-") ? stdin : fopen(path, "r");

			if (!fp) {
				fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
				status = 1;
				continue;
			}
			if (nfiles > 1) {
				if (printed)
					putchar('\n');
				printf("==> %s <==\n", !strcmp(path, "-") ? "<stdin>" : path);
				printed = 1;
			}
			const char *label = !strcmp(path, "-") ? "<stdin>" : path;

			status |= from_start ? tail_from_start(prog, fp, label, lines)
					     : tail_last_lines(prog, fp, label, lines);
			if (fp != stdin)
				fclose(fp);
		}
	}

	if (fflush(stdout) == EOF || ferror(stdout))
		status = 1;
	return status;
}
