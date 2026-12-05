#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define DEFAULT_WIDTH 80
#define COLUMN_GAP    2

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

static int list_one(const char *path)
{
	DIR *dir = opendir(path);
	struct dirent *ent;
	struct name_list list = { 0 };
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
		if (name_list_add(&list, ent->d_name)) {
			write_all(STDERR_FILENO, "ls: out of memory\n",
				  sizeof("ls: out of memory\n") - 1);
			status = 1;
			break;
		}
	}
	if (closedir(dir) < 0)
		status = 1;
	if (list.count) {
		int failed;

		qsort(list.names, list.count, sizeof(*list.names), compare_names);
		if (isatty(STDOUT_FILENO))
			failed = emit_grid(list.names, list.count, output_width());
		else
			failed = emit_plain(list.names, list.count);
		if (failed)
			status = 1;
	}
	name_list_free(&list);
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
