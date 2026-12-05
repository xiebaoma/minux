#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int is_dot_or_dotdot(const char *name)
{
	return name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'));
}

static const char *last_component(const char *path)
{
	const char *end = path + strlen(path);

	while (end > path && end[-1] == '/')
		end--;
	const char *start = end;

	while (start > path && start[-1] != '/')
		start--;
	return start;
}

static char *join_path(const char *dir, const char *name)
{
	size_t dlen = strlen(dir);
	size_t nlen = strlen(name);
	int need_slash = dlen > 0 && dir[dlen - 1] != '/';
	char *out = malloc(dlen + (size_t)need_slash + nlen + 1);

	if (!out)
		return NULL;
	memcpy(out, dir, dlen);
	if (need_slash)
		out[dlen++] = '/';
	memcpy(out + dlen, name, nlen + 1);
	return out;
}

static int remove_path(const char *prog, const char *path, int recursive, int force)
{
	struct stat st;

	if (lstat(path, &st) < 0) {
		if (force && errno == ENOENT)
			return 0;
		fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
		return 1;
	}

	if (!S_ISDIR(st.st_mode)) {
		if (unlink(path) < 0) {
			if (force && errno == ENOENT)
				return 0;
			fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
			return 1;
		}
		return 0;
	}

	if (!recursive) {
		fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(EISDIR));
		return 1;
	}

	const char *base = last_component(path);

	if (is_dot_or_dotdot(base)) {
		fprintf(stderr, "%s: refusing to remove '%s'\n", prog, path);
		return 1;
	}

	/* 先收集子项再关闭目录句柄，避免深层目录递归耗尽进程 fd 槽位。 */
	DIR *dir = opendir(path);

	if (!dir) {
		fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
		return 1;
	}

	char **names = NULL;
	size_t count = 0, cap = 0;
	int status = 0;
	struct dirent *ent;

	while ((ent = readdir(dir)) != NULL) {
		if (is_dot_or_dotdot(ent->d_name))
			continue;
		if (count == cap) {
			size_t ncap = cap ? cap * 2 : 16;
			char **nnames = realloc(names, ncap * sizeof(*nnames));

			if (!nnames) {
				fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(ENOMEM));
				status = 1;
				break;
			}
			names = nnames;
			cap = ncap;
		}
		names[count] = strdup(ent->d_name);
		if (!names[count]) {
			fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(ENOMEM));
			status = 1;
			break;
		}
		count++;
	}
	closedir(dir);

	for (size_t i = 0; i < count; i++) {
		char *child = join_path(path, names[i]);

		free(names[i]);
		if (!child) {
			fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(ENOMEM));
			status = 1;
			continue;
		}
		status |= remove_path(prog, child, recursive, force);
		free(child);
	}
	free(names);

	if (rmdir(path) < 0) {
		if (!(force && errno == ENOENT)) {
			fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
			status = 1;
		}
	}
	return status;
}

int main(int argc, char *argv[])
{
	const char *prog = argc > 0 && argv[0] ? argv[0] : "rm";
	int recursive = 0;
	int force = 0;
	int argi = 1;

	while (argi < argc && argv[argi][0] == '-' && argv[argi][1] != '\0') {
		if (!strcmp(argv[argi], "--")) {
			argi++;
			break;
		}
		for (const char *p = argv[argi] + 1; *p; p++) {
			if (*p == 'r' || *p == 'R') {
				recursive = 1;
			} else if (*p == 'f') {
				force = 1;
			} else {
				fprintf(stderr, "usage: %s [-f] [-r|-R] file ...\n", prog);
				return 1;
			}
		}
		argi++;
	}

	if (argi == argc) {
		if (force)
			return 0;
		fprintf(stderr, "usage: %s [-f] [-r|-R] file ...\n", prog);
		return 1;
	}

	int status = 0;

	for (; argi < argc; argi++)
		status |= remove_path(prog, argv[argi], recursive, force);
	return status;
}
