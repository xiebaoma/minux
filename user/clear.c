#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* 与 Linux clear 一致：光标归位、清空当前屏，并默认清除回滚缓冲（-x 保留）。 */
static const char clear_full[] = "\033[H\033[2J\033[3J";
static const char clear_screen[] = "\033[H\033[2J";

int main(int argc, char *argv[])
{
	const char *prog = argc > 0 && argv[0] ? argv[0] : "clear";
	int keep_scrollback = 0;
	int argi = 1;

	while (argi < argc && argv[argi][0] == '-' && argv[argi][1] != '\0') {
		if (!strcmp(argv[argi], "--")) {
			argi++;
			break;
		}
		for (const char *p = argv[argi] + 1; *p; p++) {
			if (*p == 'x') {
				keep_scrollback = 1;
			} else {
				fprintf(stderr, "usage: %s [-x]\n", prog);
				return 1;
			}
		}
		argi++;
	}

	if (argi < argc) {
		fprintf(stderr, "usage: %s [-x]\n", prog);
		return 1;
	}

	const char *seq = keep_scrollback ? clear_screen : clear_full;
	size_t len = keep_scrollback ? sizeof(clear_screen) - 1 : sizeof(clear_full) - 1;

	if (write_all(STDOUT_FILENO, seq, len) < 0) {
		fprintf(stderr, "%s: write <stdout>: %s\n", prog, strerror(errno));
		return 1;
	}
	return 0;
}
