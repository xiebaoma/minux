#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int parse_count(const char *s, size_t *out)
{
	char *end = NULL;

	if (!s || !isdigit((unsigned char)*s))
		return -1;
	errno = 0;
	unsigned long long v = strtoull(s, &end, 10);

	if (errno || !end || *end != '\0')
		return -1;
	*out = (size_t)v;
	return 0;
}

static int head_stream(const char *prog, FILE *fp, const char *name, size_t lines)
{
	char *buf = NULL;
	size_t cap = 0;
	int status = 0;

	for (size_t i = 0; i < lines; i++) {
		ssize_t n = getline(&buf, &cap, fp);

		if (n < 0) {
			if (ferror(fp)) {
				fprintf(stderr, "%s: read %s: %s\n", prog, name, strerror(errno));
				status = 1;
			}
			break;
		}
		if (fwrite(buf, 1, (size_t)n, stdout) != (size_t)n) {
			fprintf(stderr, "%s: write stdout: %s\n", prog, strerror(errno));
			status = 1;
			break;
		}
	}
	free(buf);
	return status;
}

int main(int argc, char *argv[])
{
	const char *prog = argc > 0 && argv[0] ? argv[0] : "head";
	size_t lines = 10;
	int argi = 1;

	while (argi < argc && argv[argi][0] == '-' && argv[argi][1] != '\0') {
		if (!strcmp(argv[argi], "--")) {
			argi++;
			break;
		}
		if (isdigit((unsigned char)argv[argi][1])) {
			if (parse_count(argv[argi] + 1, &lines) < 0) {
				fprintf(stderr, "%s: invalid line count '%s'\n", prog, argv[argi] + 1);
				return 1;
			}
			argi++;
			continue;
		}
		if (argv[argi][1] == 'n') {
			const char *val = argv[argi][2] ? argv[argi] + 2
							: (++argi < argc ? argv[argi] : NULL);

			if (!val || parse_count(val, &lines) < 0) {
				fprintf(stderr, "usage: %s [-n lines] [file ...]\n", prog);
				return 1;
			}
			argi++;
			continue;
		}
		fprintf(stderr, "usage: %s [-n lines] [file ...]\n", prog);
		return 1;
	}

	int nfiles = argc - argi;
	int status = 0;

	if (nfiles == 0) {
		status = head_stream(prog, stdin, "<stdin>", lines);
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
			status |= head_stream(prog, fp, !strcmp(path, "-") ? "<stdin>" : path, lines);
			if (fp != stdin)
				fclose(fp);
		}
	}

	if (fflush(stdout) == EOF || ferror(stdout))
		status = 1;
	return status;
}
