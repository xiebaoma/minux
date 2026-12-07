#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <unistd.h>

static int read_uptime(char *text, int size)
{
	FILE *file = fopen("/proc/uptime", "r");
	int err = 0;
	char *end = text;

	if (!file)
		return -1;
	if (!fgets(text, size, file) || ferror(file))
		err = ferror(file) ? errno : EINVAL;
	if (fclose(file) == EOF && !err)
		err = errno;
	if (err) {
		errno = err;
		return -1;
	}
	while (isdigit((unsigned char)*end))
		end++;
	if (end == text || *end != '.' || !isdigit((unsigned char)end[1]) ||
	    !isdigit((unsigned char)end[2]) || end[3] != '\n' || end[4] != '\0') {
		errno = EINVAL;
		return -1;
	}
	end[3] = '\0';
	return 0;
}

int main(int argc, char *argv[])
{
	char uptime[64];

	if (argc > 1) {
		fprintf(stderr, "usage: %s\n", argv[0]);
		return 1;
	}
	if (read_uptime(uptime, sizeof(uptime)) < 0) {
		perror("uptime: /proc/uptime");
		return 1;
	}
	if (dprintf(STDOUT_FILENO, "up %s seconds\n", uptime) < 0) {
		perror("uptime: stdout");
		return 1;
	}
	return 0;
}
