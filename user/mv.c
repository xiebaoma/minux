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

static int copy_tree(const char *prog, const char *src, const char *dst)
{
	struct stat src_st, dst_st;

	if (lstat(src, &src_st) < 0) {
		fprintf(stderr, "%s: %s: %s\n", prog, src, strerror(errno));
		return 1;
	}
	if (!S_ISDIR(src_st.st_mode)) {
		if (lstat(dst, &dst_st) == 0 && S_ISDIR(dst_st.st_mode)) {
			fprintf(stderr, "%s: %s: %s\n", prog, dst, strerror(EISDIR));
			return 1;
		}
		int sfd = open(src, O_RDONLY);

		if (sfd < 0) {
			fprintf(stderr, "%s: %s: %s\n", prog, src, strerror(errno));
			return 1;
		}
		mode_t mode = (src_st.st_mode & 0777U) ? (src_st.st_mode & 0777U) : 0644U;
		int dfd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode);

		if (dfd < 0) {
			fprintf(stderr, "%s: %s: %s\n", prog, dst, strerror(errno));
			close(sfd);
			return 1;
		}
		char buf[4096];
		int err = 0;

		for (;;) {
			ssize_t n = read(sfd, buf, sizeof(buf));

			if (n < 0) {
				if (errno == EINTR)
					continue;
				fprintf(stderr, "%s: read %s: %s\n", prog, src, strerror(errno));
				err = 1;
				break;
			}
			if (n == 0)
				break;
			if (write_all(dfd, buf, (size_t)n) < 0) {
				fprintf(stderr, "%s: write %s: %s\n", prog, dst, strerror(errno));
				err = 1;
				break;
			}
		}
		if (close(dfd) < 0) {
			fprintf(stderr, "%s: close %s: %s\n", prog, dst, strerror(errno));
			err = 1;
		}
		close(sfd);
		return err;
	}

	if (lstat(dst, &dst_st) == 0) {
		if (!S_ISDIR(dst_st.st_mode)) {
			fprintf(stderr, "%s: %s: %s\n", prog, dst, strerror(ENOTDIR));
			return 1;
		}
	} else {
		mode_t mode = (src_st.st_mode & 0777U) ? (src_st.st_mode & 0777U) : 0755U;

		if (mkdir(dst, mode) < 0) {
			fprintf(stderr, "%s: %s: %s\n", prog, dst, strerror(errno));
			return 1;
		}
	}

	DIR *dir = opendir(src);

	if (!dir) {
		fprintf(stderr, "%s: %s: %s\n", prog, src, strerror(errno));
		return 1;
	}
	char **names = NULL;
	size_t count = 0, cap = 0;
	int err = 0;
	struct dirent *ent;

	while ((ent = readdir(dir)) != NULL) {
		if (is_dot_or_dotdot(ent->d_name))
			continue;
		if (count == cap) {
			size_t ncap = cap ? cap * 2 : 16;
			char **nnames = realloc(names, ncap * sizeof(*nnames));

			if (!nnames) {
				err = 1;
				break;
			}
			names = nnames;
			cap = ncap;
		}
		names[count] = strdup(ent->d_name);
		if (!names[count]) {
			err = 1;
			break;
		}
		count++;
	}
	closedir(dir);

	for (size_t i = 0; i < count; i++) {
		char *s_child = join_path(src, names[i]);
		char *d_child = join_path(dst, names[i]);

		free(names[i]);
		if (!s_child || !d_child) {
			free(s_child);
			free(d_child);
			err = 1;
			continue;
		}
		err |= copy_tree(prog, s_child, d_child);
		free(s_child);
		free(d_child);
	}
	free(names);
	return err;
}

static int remove_tree(const char *prog, const char *path)
{
	struct stat st;

	if (lstat(path, &st) < 0) {
		fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
		return 1;
	}
	if (!S_ISDIR(st.st_mode)) {
		if (unlink(path) < 0) {
			fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
			return 1;
		}
		return 0;
	}

	DIR *dir = opendir(path);

	if (!dir) {
		fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
		return 1;
	}
	char **names = NULL;
	size_t count = 0, cap = 0;
	int err = 0;
	struct dirent *ent;

	while ((ent = readdir(dir)) != NULL) {
		if (is_dot_or_dotdot(ent->d_name))
			continue;
		if (count == cap) {
			size_t ncap = cap ? cap * 2 : 16;
			char **nnames = realloc(names, ncap * sizeof(*nnames));

			if (!nnames) {
				err = 1;
				break;
			}
			names = nnames;
			cap = ncap;
		}
		names[count] = strdup(ent->d_name);
		if (!names[count]) {
			err = 1;
			break;
		}
		count++;
	}
	closedir(dir);

	for (size_t i = 0; i < count; i++) {
		char *child = join_path(path, names[i]);

		free(names[i]);
		if (!child) {
			err = 1;
			continue;
		}
		err |= remove_tree(prog, child);
		free(child);
	}
	free(names);

	if (rmdir(path) < 0) {
		fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
		err = 1;
	}
	return err;
}

static int move_one(const char *prog, const char *src, const char *dst)
{
	struct stat src_st, dst_st;

	if (lstat(src, &src_st) < 0) {
		fprintf(stderr, "%s: %s: %s\n", prog, src, strerror(errno));
		return 1;
	}
	if (lstat(dst, &dst_st) == 0 &&
	    src_st.st_dev == dst_st.st_dev && src_st.st_ino == dst_st.st_ino)
		return 0;

	if (rename(src, dst) == 0)
		return 0;
	if (errno != EXDEV) {
		fprintf(stderr, "%s: cannot move '%s' to '%s': %s\n",
			prog, src, dst, strerror(errno));
		return 1;
	}

	/* 跨挂载点移动：仅在完整复制成功后才删除源路径。 */
	if (copy_tree(prog, src, dst) != 0)
		return 1;
	return remove_tree(prog, src);
}

int main(int argc, char *argv[])
{
	const char *prog = argc > 0 && argv[0] ? argv[0] : "mv";
	int argi = 1;

	while (argi < argc && argv[argi][0] == '-' && argv[argi][1] != '\0') {
		if (!strcmp(argv[argi], "--")) {
			argi++;
			break;
		}
		for (const char *p = argv[argi] + 1; *p; p++) {
			if (*p != 'f') {
				fprintf(stderr, "usage: %s [-f] source ... target\n", prog);
				return 1;
			}
		}
		argi++;
	}

	int npaths = argc - argi;

	if (npaths < 2) {
		fprintf(stderr, "usage: %s [-f] source ... target\n", prog);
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
			status |= move_one(prog, src, target);
			free(target);
		} else {
			status |= move_one(prog, src, dst);
		}
	}
	return status;
}
