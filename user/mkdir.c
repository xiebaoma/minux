#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static int mkdir_parents(const char *prog, const char *path, mode_t mode)
{
	char *copy = strdup(path);

	if (!copy) {
		fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(ENOMEM));
		return 1;
	}

	size_t len = strlen(copy);

	while (len > 1 && copy[len - 1] == '/')
		copy[--len] = '\0';

	for (char *p = copy + (copy[0] == '/' ? 1 : 0); *p; p++) {
		if (*p != '/')
			continue;
		*p = '\0';
		if (mkdir(copy, 0777) < 0 && errno != EEXIST) {
			fprintf(stderr, "%s: %s: %s\n", prog, copy, strerror(errno));
			free(copy);
			return 1;
		}
		if (errno == EEXIST) {
			struct stat st;

			if (stat(copy, &st) < 0 || !S_ISDIR(st.st_mode)) {
				fprintf(stderr, "%s: %s: %s\n", prog, copy, strerror(ENOTDIR));
				free(copy);
				return 1;
			}
		}
		*p = '/';
		while (p[1] == '/')
			p++;
	}

	if (mkdir(copy, mode) < 0) {
		struct stat st;

		if (errno != EEXIST || stat(copy, &st) < 0 || !S_ISDIR(st.st_mode)) {
			fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
			free(copy);
			return 1;
		}
	}
	free(copy);
	return 0;
}

int main(int argc, char *argv[])
{
	const char *prog = argc > 0 && argv[0] ? argv[0] : "mkdir";
	int parents = 0;
	mode_t mode = 0755;
	int argi = 1;

	while (argi < argc && argv[argi][0] == '-' && argv[argi][1] != '\0') {
		if (!strcmp(argv[argi], "--")) {
			argi++;
			break;
		}
		for (const char *p = argv[argi] + 1; *p; p++) {
			if (*p == 'p') {
				parents = 1;
			} else if (*p == 'm') {
				const char *val = p[1] ? p + 1 : (++argi < argc ? argv[argi] : NULL);
				char *end = NULL;

				if (!val) {
					fprintf(stderr, "usage: %s [-p] [-m mode] dir ...\n", prog);
					return 1;
				}
				errno = 0;
				unsigned long parsed = strtoul(val, &end, 8);

				if (errno || !end || *end != '\0' || parsed > 07777UL) {
					fprintf(stderr, "%s: invalid mode '%s'\n", prog, val);
					return 1;
				}
				mode = (mode_t)parsed;
				break;
			} else {
				fprintf(stderr, "usage: %s [-p] [-m mode] dir ...\n", prog);
				return 1;
			}
		}
		argi++;
	}

	if (argi == argc) {
		fprintf(stderr, "usage: %s [-p] [-m mode] dir ...\n", prog);
		return 1;
	}

	int status = 0;

	for (; argi < argc; argi++) {
		const char *path = argv[argi];

		if (parents) {
			status |= mkdir_parents(prog, path, mode);
		} else if (mkdir(path, mode) < 0) {
			fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
			status = 1;
		}
	}
	return status;
}
