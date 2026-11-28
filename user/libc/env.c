#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define EXEC_PATH_MAX 128

char **environ;

char *getenv(const char *name)
{
	size_t len;

	if (!name || !*name || strchr(name, '=') || !environ)
		return NULL;
	len = strlen(name);
	for (char **ep = environ; *ep; ep++) {
		if (!strncmp(*ep, name, len) && (*ep)[len] == '=')
			return *ep + len + 1;
	}
	return NULL;
}

int execvp(const char *file, char *const argv[])
{
	const char *path;
	size_t file_len;
	int saved_errno = ENOENT;

	if (!file) {
		errno = EFAULT;
		return -1;
	}
	if (!*file) {
		errno = ENOENT;
		return -1;
	}
	if (strchr(file, '/'))
		return execve(file, argv, environ);

	path = getenv("PATH");
	if (!path)
		path = "/bin";
	file_len = strlen(file);

	for (const char *p = path;;) {
		const char *colon = strchr(p, ':');
		size_t dir_len = colon ? (size_t)(colon - p) : strlen(p);
		int need_slash = dir_len > 0 && p[dir_len - 1] != '/';
		char candidate[EXEC_PATH_MAX];
		int err;

		if (dir_len + (size_t)need_slash + file_len + 1 > sizeof(candidate)) {
			err = ENAMETOOLONG;
		} else {
			char *dst = candidate;

			if (dir_len) {
				memcpy(dst, p, dir_len);
				dst += dir_len;
			}
			if (need_slash)
				*dst++ = '/';
			memcpy(dst, file, file_len + 1);
			execve(candidate, argv, environ);
			err = errno;
		}
		if (err == E2BIG) {
			errno = E2BIG;
			return -1;
		}
		if (err != ENOENT && err != ENOTDIR && saved_errno == ENOENT)
			saved_errno = err;
		if (!colon)
			break;
		p = colon + 1;
	}
	errno = saved_errno;
	return -1;
}
