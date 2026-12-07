#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int read_meminfo(unsigned long *total, unsigned long *free_kb)
{
	enum { MEM_TOTAL = 1, MEM_FREE = 2 };
	FILE *file = fopen("/proc/meminfo", "r");
	char line[128];
	int seen = 0, err = 0;

	if (!file)
		return -1;
	while (fgets(line, sizeof(line), file) && !ferror(file)) {
		char *value, *end;
		unsigned long *field;
		int bit;

		if (!strncmp(line, "MemTotal:", sizeof("MemTotal:") - 1)) {
			value = line + sizeof("MemTotal:") - 1;
			field = total;
			bit = MEM_TOTAL;
		} else if (!strncmp(line, "MemFree:", sizeof("MemFree:") - 1)) {
			value = line + sizeof("MemFree:") - 1;
			field = free_kb;
			bit = MEM_FREE;
		} else {
			continue;
		}
		while (*value == ' ' || *value == '\t')
			value++;
		errno = 0;
		*field = strtoul(value, &end, 10);
		if (!isdigit((unsigned char)*value) || errno || strcmp(end, " kB\n") || (seen & bit)) {
			err = EINVAL;
			break;
		}
		seen |= bit;
	}
	if (!err && ferror(file))
		err = errno;
	if (fclose(file) == EOF && !err)
		err = errno;
	if (!err && (seen != (MEM_TOTAL | MEM_FREE) || *free_kb > *total))
		err = EINVAL;
	if (err) {
		errno = err;
		return -1;
	}
	return 0;
}

int main(int argc, char *argv[])
{
	unsigned long total, free_kb;

	if (argc > 1) {
		fprintf(stderr, "usage: %s\n", argv[0]);
		return 1;
	}
	if (read_meminfo(&total, &free_kb) < 0) {
		perror("free: /proc/meminfo");
		return 1;
	}
	if (dprintf(STDOUT_FILENO, "%-5s %12s %12s %12s\nMem:  %12lu %12lu %12lu\n",
		    "", "total", "used", "free", total, total - free_kb, free_kb) < 0) {
		perror("free: stdout");
		return 1;
	}
	return 0;
}
