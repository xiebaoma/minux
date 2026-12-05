#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char *argv[])
{
	const char *prog = argc > 0 && argv[0] ? argv[0] : "tee";
	int append = 0;
	int ignore_int = 0;
	int argi = 1;

	while (argi < argc && argv[argi][0] == '-' && argv[argi][1] != '\0') {
		if (!strcmp(argv[argi], "--")) {
			argi++;
			break;
		}
		for (const char *p = argv[argi] + 1; *p; p++) {
			if (*p == 'a') {
				append = 1;
			} else if (*p == 'i') {
				ignore_int = 1;
			} else {
				fprintf(stderr, "usage: %s [-ai] [file ...]\n", prog);
				return 1;
			}
		}
		argi++;
	}

	if (ignore_int)
		signal(SIGINT, SIG_IGN);

	int nfiles = argc - argi;
	int *fds = NULL;
	int status = 0;

	if (nfiles > 0) {
		fds = malloc((size_t)nfiles * sizeof(*fds));
		if (!fds) {
			fprintf(stderr, "%s: %s\n", prog, strerror(ENOMEM));
			return 1;
		}
		int oflags = O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC);

		for (int i = 0; i < nfiles; i++) {
			fds[i] = open(argv[argi + i], oflags, 0666);
			if (fds[i] < 0) {
				fprintf(stderr, "%s: %s: %s\n", prog, argv[argi + i],
					strerror(errno));
				status = 1;
			}
		}
	}

	char buf[4096];

	for (;;) {
		ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));

		if (n < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "%s: read <stdin>: %s\n", prog, strerror(errno));
			status = 1;
			break;
		}
		if (n == 0)
			break;
		if (write_all(STDOUT_FILENO, buf, (size_t)n) < 0) {
			fprintf(stderr, "%s: write <stdout>: %s\n", prog, strerror(errno));
			status = 1;
		}
		for (int i = 0; i < nfiles; i++) {
			if (fds[i] < 0)
				continue;
			if (write_all(fds[i], buf, (size_t)n) < 0) {
				fprintf(stderr, "%s: write %s: %s\n", prog, argv[argi + i],
					strerror(errno));
				close(fds[i]);
				fds[i] = -1;
				status = 1;
			}
		}
	}

	for (int i = 0; i < nfiles; i++) {
		if (fds[i] >= 0 && close(fds[i]) < 0) {
			fprintf(stderr, "%s: close %s: %s\n", prog, argv[argi + i],
				strerror(errno));
			status = 1;
		}
	}
	free(fds);
	return status;
}
