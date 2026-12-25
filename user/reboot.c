#include <stdio.h>
#include <sys/reboot.h>

int main(int argc, char *argv[])
{
	const char *prog = argc > 0 && argv[0] ? argv[0] : "reboot";

	if (argc > 1) {
		fprintf(stderr, "usage: %s\n", prog);
		return 1;
	}
	if (reboot(RB_AUTOBOOT) < 0) {
		perror(prog);
		return 1;
	}
	return 0;
}
