#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum {
	PS_USER = 1U << 0,
	PS_KERNEL = 1U << 1,
};

struct proc_stat {
	int ppid, pgid;
	char state;
	char *name;
};

static int parse_id(const char *text, char **end)
{
	long id;

	if (!isdigit((unsigned char)*text) ||
	    (text[0] == '0' && isdigit((unsigned char)text[1])))
		return -1;
	errno = 0;
	id = strtol(text, end, 10);
	return (!errno && id >= 0 && id <= INT_MAX) ? (int)id : -1;
}

static int parse_stat(char *text, int pid, struct proc_stat *stat)
{
	char *end;

	if (parse_id(text, &end) != pid || end[0] != ' ' || end[1] != '(')
		return -1;
	stat->name = end + 2;
	/* 文件名可含空格和右括号，末尾的右括号才结束 comm。 */
	char *name_end = strrchr(stat->name, ')');

	if (!name_end || name_end[1] != ' ' || !name_end[2] ||
	    !strchr("RSDZ", name_end[2]) || name_end[3] != ' ')
		return -1;
	stat->state = name_end[2];
	stat->ppid = parse_id(name_end + 4, &end);
	if (stat->ppid < 0 || *end != ' ')
		return -1;
	stat->pgid = parse_id(end + 1, &end);
	if (stat->pgid < 0 || (pid == 0 && stat->pgid != 0) ||
	    (stat->pgid == 0 && stat->ppid != 0) || strcmp(end, "\n"))
		return -1;
	*name_end = '\0';
	for (char *p = stat->name; *p; p++)
		if (iscntrl((unsigned char)*p))
			*p = '?';
	return 0;
}

static int read_stat(int fd, char *text, size_t size)
{
	size_t used = 0;

	while (used < size - 1) {
		ssize_t n = read(fd, text + used, size - 1 - used);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (!n) {
			text[used] = '\0';
			return 0;
		}
		used += (size_t)n;
	}
	errno = EOVERFLOW;
	return -1;
}

static int print_process(int procfd, int pid, unsigned int filter)
{
	char path[sizeof("2147483647/stat")], text[128];
	struct proc_stat stat;

	snprintf(path, sizeof(path), "%d/stat", pid);
	int fd = openat(procfd, path, O_RDONLY);

	if (fd < 0) {
		/* readdir 已返回 PID 后，任务可能已退出或被父进程回收。 */
		if (errno == ENOENT)
			return 0;
	} else {
		int err = read_stat(fd, text, sizeof(text)) < 0 ? errno : 0;

		if (close(fd) < 0 && !err)
			err = errno;
		if (!err && parse_stat(text, pid, &stat) == 0) {
			unsigned int kind = stat.pgid == 0 ? PS_KERNEL : PS_USER;

			if (!(filter & kind))
				return 0;
			int n = stat.pgid == 0
				? dprintf(STDOUT_FILENO, "%6d %6d %6d %4c [%s]\n",
					  pid, stat.ppid, stat.pgid, stat.state, stat.name)
				: dprintf(STDOUT_FILENO, "%6d %6d %6d %4c %s\n",
					  pid, stat.ppid, stat.pgid, stat.state, stat.name);
			if (n < 0) {
				perror("ps: stdout");
				return -1;
			}
			return 0;
		}
		errno = err ? err : EINVAL;
	}
	fprintf(stderr, "ps: /proc/%s: %s\n", path, strerror(errno));
	return -1;
}

static int list_processes(DIR *dir, unsigned int filter)
{
	if (dprintf(STDOUT_FILENO, "%6s %6s %6s %4s %s\n",
		    "PID", "PPID", "PGID", "STAT", "COMMAND") < 0) {
		perror("ps: stdout");
		return -1;
	}
	for (;;) {
		char *end;
		struct dirent *entry;

		errno = 0;
		entry = readdir(dir);
		if (!entry) {
			if (!errno)
				return 0;
			perror("ps: /proc");
			return -1;
		}
		if (entry->d_type != DT_DIR)
			continue;
		int pid = parse_id(entry->d_name, &end);

		if (pid < 0 || *end)
			continue;
		if (pid == 0 && !(filter & PS_KERNEL))
			continue;
		if (print_process(dirfd(dir), pid, filter) < 0)
			return -1;
	}
}

static int parse_options(int argc, char *argv[], unsigned int *out)
{
	const char *prog = (argc > 0 && argv[0] && argv[0][0]) ? argv[0] : "ps";
	unsigned int filter = 0;
	int argi = 1;

	while (argi < argc && argv[argi][0] == '-' && argv[argi][1]) {
		const char *opt = argv[argi] + 1;

		if (!strcmp(opt, "-")) {
			argi++;
			break;
		}
		for (; *opt; opt++) {
			switch (*opt) {
			case 'u':
				filter |= PS_USER;
				break;
			case 'k':
				filter |= PS_KERNEL;
				break;
			case 'a':
			case 'e':
				filter |= PS_USER | PS_KERNEL;
				break;
			default:
				fprintf(stderr, "ps: invalid option -- '%c'\n", *opt);
				fprintf(stderr, "usage: %s [-aeuk]\n", prog);
				return -1;
			}
		}
		argi++;
	}
	if (argi < argc) {
		fprintf(stderr, "usage: %s [-aeuk]\n", prog);
		return -1;
	}
	*out = filter ? filter : PS_USER;
	return 0;
}

int main(int argc, char *argv[])
{
	unsigned int filter;

	if (parse_options(argc, argv, &filter) < 0)
		return 1;
	DIR *dir = opendir("/proc");

	if (!dir) {
		perror("ps: /proc");
		return 1;
	}
	int err = list_processes(dir, filter);

	if (closedir(dir) < 0 && !err) {
		perror("ps: /proc");
		err = -1;
	}
	return err != 0;
}
