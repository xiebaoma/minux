#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define DEFAULT_WIDTH 80
#define COLUMN_GAP    2

struct ls_options {
	int all;
	int long_format;
	int human_readable;
};

struct name_list {
	char **names;
	size_t count;
	size_t capacity;
};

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

static void name_list_free(struct name_list *list)
{
	for (size_t i = 0; i < list->count; i++)
		free(list->names[i]);
	free(list->names);
	list->names = NULL;
	list->count = 0;
	list->capacity = 0;
}

static int name_list_add(struct name_list *list, const char *name)
{
	if (list->count == list->capacity) {
		size_t capacity = list->capacity ? list->capacity * 2 : 32;
		char **grown = realloc(list->names, capacity * sizeof(*grown));

		if (!grown)
			return -1;
		list->names = grown;
		list->capacity = capacity;
	}
	char *copy = strdup(name);

	if (!copy)
		return -1;
	list->names[list->count++] = copy;
	return 0;
}

static int compare_names(const void *left, const void *right)
{
	return strcmp(*(char *const *)left, *(char *const *)right);
}

/* 与 Linux ls 一致：COLUMNS 优先，其次询问终端，最后退回 80 列。 */
static size_t output_width(void)
{
	const char *columns = getenv("COLUMNS");
	struct winsize size;

	if (columns && *columns) {
		char *end;
		long value = strtol(columns, &end, 10);

		if (!*end && value > 0)
			return (size_t)value;
	}
	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col)
		return size.ws_col;
	return DEFAULT_WIDTH;
}

static int emit_spaces(size_t count)
{
	/* 32 个空格，长于列间距的常见取值。 */
	static const char spaces[] = "                                ";

	while (count) {
		size_t chunk = count < sizeof(spaces) ? count : sizeof(spaces);

		if (write_all(STDOUT_FILENO, spaces, chunk))
			return -1;
		count -= chunk;
	}
	return 0;
}

/* 列优先填充：第 col 列从 names[col * rows] 开始，每列最多 rows 个名字。 */
static int emit_columns(char *const *names, size_t count,
			const size_t *widths, size_t rows)
{
	for (size_t row = 0; row < rows; row++) {
		size_t last = (count - 1 - row) / rows;

		for (size_t col = 0; col <= last; col++) {
			const char *name = names[col * rows + row];
			size_t length = strlen(name);

			if (write_all(STDOUT_FILENO, name, length))
				return -1;
			if (col < last &&
			    emit_spaces(widths[col] - length + COLUMN_GAP))
				return -1;
		}
		if (write_all(STDOUT_FILENO, "\n", 1))
			return -1;
	}
	return 0;
}

/* 计算按 rows 行排布时每列的最大名字宽度与整行总宽度。 */
static void column_widths(char *const *names, size_t count, size_t rows,
			  size_t *widths, size_t *total)
{
	size_t columns = (count + rows - 1) / rows;
	size_t sum = 0;

	for (size_t col = 0; col < columns; col++) {
		size_t width = 0;
		size_t end = (col + 1) * rows;

		if (end > count)
			end = count;
		for (size_t i = col * rows; i < end; i++) {
			size_t length = strlen(names[i]);

			if (length > width)
				width = length;
		}
		widths[col] = width;
		sum += width;
		if (col + 1 < columns)
			sum += COLUMN_GAP;
	}
	*total = sum;
}

static int emit_plain(char *const *names, size_t count)
{
	for (size_t i = 0; i < count; i++)
		if (emit_line(names[i]))
			return -1;
	return 0;
}

static int emit_grid(char *const *names, size_t count, size_t width)
{
	size_t *widths = malloc(count * sizeof(*widths));
	size_t rows;

	if (!widths)
		return emit_plain(names, count);
	/* 行数越少列数越多；取能塞进终端宽度的最少行数。 */
	for (rows = 1; rows < count; rows++) {
		size_t total;

		column_widths(names, count, rows, widths, &total);
		if (total <= width) {
			int result = emit_columns(names, count, widths, rows);

			free(widths);
			return result;
		}
	}
	free(widths);
	return emit_plain(names, count);
}

static void format_mode(mode_t st_mode, char mode[11])
{
	switch (st_mode & S_IFMT) {
	case S_IFREG: mode[0] = '-'; break;
	case S_IFDIR: mode[0] = 'd'; break;
	case S_IFCHR: mode[0] = 'c'; break;
	case S_IFBLK: mode[0] = 'b'; break;
	case S_IFIFO: mode[0] = 'p'; break;
	case S_IFLNK: mode[0] = 'l'; break;
	case S_IFSOCK: mode[0] = 's'; break;
	default: mode[0] = '?'; break;
	}
	mode[1] = st_mode & S_IRUSR ? 'r' : '-';
	mode[2] = st_mode & S_IWUSR ? 'w' : '-';
	mode[3] = st_mode & S_IXUSR ? 'x' : '-';
	mode[4] = st_mode & S_IRGRP ? 'r' : '-';
	mode[5] = st_mode & S_IWGRP ? 'w' : '-';
	mode[6] = st_mode & S_IXGRP ? 'x' : '-';
	mode[7] = st_mode & S_IROTH ? 'r' : '-';
	mode[8] = st_mode & S_IWOTH ? 'w' : '-';
	mode[9] = st_mode & S_IXOTH ? 'x' : '-';
	if (st_mode & S_ISUID)
		mode[3] = st_mode & S_IXUSR ? 's' : 'S';
	if (st_mode & S_ISGID)
		mode[6] = st_mode & S_IXGRP ? 's' : 'S';
	if (st_mode & S_ISVTX)
		mode[9] = st_mode & S_IXOTH ? 't' : 'T';
	mode[10] = '\0';
}

static void format_size(off_t size, int human, char buf[32])
{
	static const char units[] = " KMGTPE";
	unsigned long bytes = size > 0 ? (unsigned long)size : 0;
	unsigned long unit = 1;
	size_t index = 0;

	if (!human) {
		snprintf(buf, 32, "%ld", (long)size);
		return;
	}
	while (units[index + 1] && bytes >= unit * 1024) {
		unit *= 1024;
		index++;
	}
	if (unit == 1) {
		snprintf(buf, 32, "%lu", bytes);
		return;
	}

	unsigned long whole = bytes / unit;
	unsigned long remainder = bytes % unit;

	if (whole < 10) {
		unsigned long tenths = (remainder * 10 + unit - 1) / unit;

		if (tenths == 10) {
			whole++;
			tenths = 0;
		}
		if (whole == 10)
			snprintf(buf, 32, "%lu%c", whole, units[index]);
		else
			snprintf(buf, 32, "%lu.%lu%c", whole, tenths, units[index]);
	} else {
		if (remainder)
			whole++;
		snprintf(buf, 32, "%lu%c", whole, units[index]);
	}
}

/* 系统尚无本地时区与 time 接口，修改时间按 UTC 显示。 */
static void format_time(time_t timestamp, char buf[32])
{
	static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
	static const unsigned char month_days[] = {
		31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31
	};
	unsigned long seconds = timestamp > 0 ? (unsigned long)timestamp : 0;
	unsigned long days = seconds / 86400;
	unsigned int hour = (seconds % 86400) / 3600;
	unsigned int minute = (seconds % 3600) / 60;
	unsigned int year = 1970;
	unsigned int month = 0;

	for (;;) {
		unsigned int year_days = 365 +
			(year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));

		if (days < year_days)
			break;
		days -= year_days;
		year++;
	}
	for (month = 0; month < 12; month++) {
		unsigned int length = month_days[month];

		if (month == 1 && year % 4 == 0 &&
		    (year % 100 != 0 || year % 400 == 0))
			length++;
		if (days < length)
			break;
		days -= length;
	}
	snprintf(buf, 32, "%.3s %02lu %02u:%02u", months + month * 3,
		 days + 1, hour, minute);
}

static int emit_long_entry(const struct stat *st, const char *name, int human)
{
	char mode[11];
	char size[32];
	char time[32];

	format_mode(st->st_mode, mode);
	format_size(st->st_size, human, size);
	format_time(st->st_mtime, time);
	return dprintf(STDOUT_FILENO, "%s %u root root %s %s %s\n", mode,
		       (unsigned int)st->st_nlink, size, time, name) < 0;
}

static int emit_long_dir(DIR *dir, char *const *names, size_t count, int human)
{
	struct stat *stats = NULL;
	long total = 0;
	int status = 0;

	if (count) {
		stats = malloc(count * sizeof(*stats));
		if (!stats) {
			write_all(STDERR_FILENO, "ls: out of memory\n",
				  sizeof("ls: out of memory\n") - 1);
			return 1;
		}
	}
	for (size_t i = 0; i < count; i++) {
		if (fstatat(dirfd(dir), names[i], &stats[i], AT_SYMLINK_NOFOLLOW) < 0) {
			report_error(names[i]);
			stats[i].st_mode = 0;
			status = 1;
			continue;
		}
		total += (stats[i].st_blocks + 1) / 2;
	}
	if (human) {
		char size[32];

		format_size(total * 1024, 1, size);
		if (dprintf(STDOUT_FILENO, "total %s\n", size) < 0)
			status = 1;
	} else if (dprintf(STDOUT_FILENO, "total %ld\n", total) < 0) {
		status = 1;
	}
	for (size_t i = 0; i < count; i++) {
		if (stats[i].st_mode && emit_long_entry(&stats[i], names[i], human))
			status = 1;
	}
	free(stats);
	return status;
}

static int list_one(const char *path, const struct ls_options *options)
{
	DIR *dir = opendir(path);
	struct dirent *ent;
	struct name_list list = { 0 };
	int status = 0;

	if (!dir) {
		if (errno == ENOTDIR) {
			if (options->long_format) {
				struct stat st;

				if (lstat(path, &st) == 0)
					return emit_long_entry(&st, path,
							       options->human_readable) ? 1 : 0;
			} else {
				int fd = open(path, O_RDONLY);

				if (fd >= 0) {
					close(fd);
					return emit_line(path) ? 1 : 0;
				}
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
		if (!options->all && ent->d_name[0] == '.')
			continue;
		if (name_list_add(&list, ent->d_name)) {
			write_all(STDERR_FILENO, "ls: out of memory\n",
				  sizeof("ls: out of memory\n") - 1);
			status = 1;
			break;
		}
	}
	if (list.count)
		qsort(list.names, list.count, sizeof(*list.names), compare_names);
	if (options->long_format) {
		if (emit_long_dir(dir, list.names, list.count,
				  options->human_readable))
			status = 1;
	} else if (list.count) {
		int failed;

		if (isatty(STDOUT_FILENO))
			failed = emit_grid(list.names, list.count, output_width());
		else
			failed = emit_plain(list.names, list.count);
		if (failed)
			status = 1;
	}
	if (closedir(dir) < 0)
		status = 1;
	name_list_free(&list);
	return status;
}

int main(int argc, char **argv)
{
	struct ls_options options = { 0 };
	char *here[] = { ".", NULL };
	char **paths;
	int argi = 1;
	int status = 0;

	while (argi < argc && argv[argi][0] == '-' && argv[argi][1]) {
		const char *option = argv[argi] + 1;

		if (!strcmp(option, "-")) {
			argi++;
			break;
		}
		for (; *option; option++) {
			switch (*option) {
			case 'a': options.all = 1; break;
			case 'l': options.long_format = 1; break;
			case 'h': options.human_readable = 1; break;
			default:
				fprintf(stderr, "ls: invalid option -- '%c'\n", *option);
				fprintf(stderr, "usage: ls [-alh] [file ...]\n");
				return 2;
			}
		}
		argi++;
	}
	paths = argi < argc ? argv + argi : here;
	for (; *paths; paths++) {
		if (list_one(*paths, &options))
			status = 1;
	}
	return status;
}
