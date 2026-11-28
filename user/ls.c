#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include "output.h"

static void report_error(const char *path)
{
	write_all(STDERR_FILENO, "ls: cannot access ", 18);
	write_all(STDERR_FILENO, path, strlen(path));
	write_all(STDERR_FILENO, "\n", 1);
}

static int emit_line(const char *name)
{
	if (write_all(STDOUT_FILENO, name, strlen(name)) ||
	    write_all(STDOUT_FILENO, "\n", 1))
		return -1;
	return 0;
}

static int list_one(const char *path)
{
	DIR *dir = opendir(path);
	struct dirent *ent;
	int status = 0;

	if (!dir) {
		if (errno == ENOTDIR) {
			int fd = open(path, O_RDONLY);

			if (fd >= 0) {
				close(fd);
				return emit_line(path) ? 1 : 0;
			}
		}
		report_error(path);
		return 1;
	}
	for (;;) {
		errno = 0;
		ent = readdir(dir);
		if (!ent) {
			if (errno) {
				report_error(path);
				status = 1;
			}
			break;
		}
		if (ent->d_name[0] == '.')
			continue;
		if (emit_line(ent->d_name)) {
			closedir(dir);
			return 1;
		}
	}
	if (closedir(dir) < 0)
		status = 1;
	return status;
}

int main(int argc, char **argv)
{
	char *here[] = { ".", NULL };
	char **paths = argc > 1 ? argv + 1 : here;
	int status = 0;

	for (; *paths; paths++) {
		if (list_one(*paths))
			status = 1;
	}
	return status;
}
