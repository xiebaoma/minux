#include <libgen.h>
#include <string.h>

static char dot[] = ".";
static char slash[] = "/";

char *basename(char *path)
{
	if (!path || !*path)
		return dot;

	size_t i = strlen(path) - 1;

	while (i > 0 && path[i] == '/')
		path[i--] = '\0';
	if (i == 0 && path[0] == '/')
		return slash;
	while (i > 0 && path[i - 1] != '/')
		i--;
	return path + i;
}

char *dirname(char *path)
{
	if (!path || !*path)
		return dot;

	size_t i = strlen(path) - 1;

	while (path[i] == '/') {
		if (!i)
			return slash;
		i--;
	}
	while (path[i] != '/') {
		if (!i)
			return dot;
		i--;
	}
	while (i > 0 && path[i] == '/')
		i--;
	path[i + 1] = '\0';
	return path;
}
