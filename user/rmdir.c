#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	const char *prog = argc && argv[0] ? argv[0] : "rmdir";
	int first = argc > 1 && !strcmp(argv[1], "--") ? 2 : 1;
	int status = 0;

	if (first >= argc) {
		fprintf(stderr, "usage: %s dir ...\n", prog);
		return 1;
	}
	for (int i = first; i < argc; i++) {
		if (rmdir(argv[i]) < 0) {
			fprintf(stderr, "%s: %s: %s\n", prog, argv[i], strerror(errno));
			status = 1;
		}
	}
	return status;
}
