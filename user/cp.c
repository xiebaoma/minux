#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int is_dot_or_dotdot(const char *name)
{
	return name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'));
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

static const char *path_base(const char *path, size_t *out_len)
{
	size_t len = strlen(path);

	while (len > 1 && path[len - 1] == '/')
		len--;
	size_t start = len;

	while (start > 0 && path[start - 1] != '/')
		start--;
	*out_len = len - start;
	return path + start;
}

static int copy_file(const char *prog, const char *src, const char *dst,
		     const struct stat *src_st, int force)
{
	struct stat dst_st;

	if (stat(dst, &dst_st) == 0) {
		if (dst_st.st_dev == src_st->st_dev && dst_st.st_ino == src_st->st_ino) {
			fprintf(stderr, "%s: '%s' and '%s' are the same file\n", prog, src, dst);
			return 1;
		}
		if (S_ISDIR(dst_st.st_mode)) {
			fprintf(stderr, "%s: cannot overwrite directory '%s' with non-directory\n",
				prog, dst);
			return 1;
		}
	}

	int sfd = open(src, O_RDONLY);

	if (sfd < 0) {
		fprintf(stderr, "%s: %s: %s\n", prog, src, strerror(errno));
		return 1;
	}

	mode_t mode = (src_st->st_mode & 0777U) ? (src_st->st_mode & 0777U) : 0644U;
	int dfd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode);

	if (dfd < 0 && force) {
		if (unlink(dst) == 0)
			dfd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode);
	}
	if (dfd < 0) {
		fprintf(stderr, "%s: %s: %s\n", prog, dst, strerror(errno));
		close(sfd);
		return 1;
	}

	char buf[4096];
	int status = 0;

	for (;;) {
		ssize_t n = read(sfd, buf, sizeof(buf));

		if (n < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "%s: read %s: %s\n", prog, src, strerror(errno));
			status = 1;
			break;
		}
		if (n == 0)
			break;
		if (write_all(dfd, buf, (size_t)n) < 0) {
			fprintf(stderr, "%s: write %s: %s\n", prog, dst, strerror(errno));
			status = 1;
			break;
		}
	}

	if (close(dfd) < 0) {
		fprintf(stderr, "%s: close %s: %s\n", prog, dst, strerror(errno));
		status = 1;
	}
	close(sfd);
	return status;
}

static int copy_entry(const char *prog, const char *src, const char *dst,
		      int recursive, int force)
{
	struct stat src_st;

	if (stat(src, &src_st) < 0) {
		fprintf(stderr, "%s: %s: %s\n", prog, src, strerror(errno));
		return 1;
	}
	if (!S_ISDIR(src_st.st_mode))
		return copy_file(prog, src, dst, &src_st, force);

	if (!recursive) {
		fprintf(stderr, "%s: -r not specified; omitting directory '%s'\n", prog, src);
		return 1;
	}

	struct stat dst_st;

	if (stat(dst, &dst_st) == 0) {
		if (dst_st.st_dev == src_st.st_dev && dst_st.st_ino == src_st.st_ino) {
			fprintf(stderr, "%s: cannot copy directory '%s' into itself\n", prog, src);
			return 1;
		}
		if (!S_ISDIR(dst_st.st_mode)) {
			fprintf(stderr, "%s: cannot overwrite non-directory '%s' with directory '%s'\n",
				prog, dst, src);
			return 1;
		}
	}

	/* 先快照源目录子项再建目标目录，避免 cp -r dir dir/sub 陷入无限递归。 */
	DIR *dir = opendir(src);

	if (!dir) {
		fprintf(stderr, "%s: %s: %s\n", prog, src, strerror(errno));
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
				fprintf(stderr, "%s: %s: %s\n", prog, src, strerror(ENOMEM));
				status = 1;
				break;
			}
			names = nnames;
			cap = ncap;
		}
		names[count] = strdup(ent->d_name);
		if (!names[count]) {
			fprintf(stderr, "%s: %s: %s\n", prog, src, strerror(ENOMEM));
			status = 1;
			break;
		}
		count++;
	}
	closedir(dir);

	if (stat(dst, &dst_st) != 0) {
		mode_t mode = (src_st.st_mode & 0777U) ? (src_st.st_mode & 0777U) : 0755U;

		if (mkdir(dst, mode) < 0) {
			fprintf(stderr, "%s: %s: %s\n", prog, dst, strerror(errno));
			for (size_t i = 0; i < count; i++)
				free(names[i]);
			free(names);
			return 1;
		}
	}

	for (size_t i = 0; i < count; i++) {
		char *s_child = join_path(src, names[i]);
		char *d_child = join_path(dst, names[i]);

		free(names[i]);
		if (!s_child || !d_child) {
			fprintf(stderr, "%s: %s\n", prog, strerror(ENOMEM));
			free(s_child);
			free(d_child);
			status = 1;
			continue;
		}
		status |= copy_entry(prog, s_child, d_child, recursive, force);
		free(s_child);
		free(d_child);
	}
	free(names);
	return status;
}

int main(int argc, char *argv[])
{
	const char *prog = argc > 0 && argv[0] ? argv[0] : "cp";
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
				fprintf(stderr, "usage: %s [-f] [-r|-R] source ... target\n", prog);
				return 1;
			}
		}
		argi++;
	}

	int npaths = argc - argi;

	if (npaths < 2) {
		fprintf(stderr, "usage: %s [-f] [-r|-R] source ... target\n", prog);
		return 1;
	}

	const char *dst = argv[argc - 1];
	struct stat dst_st;
	int dst_is_dir = stat(dst, &dst_st) == 0 && S_ISDIR(dst_st.st_mode);

	if (npaths > 2 && !dst_is_dir) {
		fprintf(stderr, "%s: target '%s' is not a directory\n", prog, dst);
		return 1;
	}

	int status = 0;

	for (int i = argi; i < argc - 1; i++) {
		const char *src = argv[i];

		if (dst_is_dir) {
			size_t blen;
			const char *base = path_base(src, &blen);
			char *name = strndup(base, blen);
			char *target = name ? join_path(dst, name) : NULL;

			free(name);
			if (!target) {
				fprintf(stderr, "%s: %s\n", prog, strerror(ENOMEM));
				status = 1;
				continue;
			}
			status |= copy_entry(prog, src, target, recursive, force);
			free(target);
		} else {
			status |= copy_entry(prog, src, dst, recursive, force);
		}
	}
	return status;
}
