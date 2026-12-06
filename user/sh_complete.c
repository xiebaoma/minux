#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "sh_complete.h"

#define DEFAULT_WIDTH 80
#define COLUMN_GAP    2

struct match_list {
	struct sh_match *items;
	size_t count;
	size_t capacity;
};

struct token_info {
	size_t start;
	int is_cmd;
	int had_quote;
	char open_quote;
};

void free_completion(struct sh_completion *comp)
{
	if (!comp)
		return;
	free(comp->line);
	for (size_t i = 0; i < comp->count; i++)
		free(comp->matches[i].name);
	free(comp->matches);
	*comp = (struct sh_completion){ 0 };
}

static void match_list_free(struct match_list *list)
{
	for (size_t i = 0; i < list->count; i++)
		free(list->items[i].name);
	free(list->items);
	*list = (struct match_list){ 0 };
}

static int match_list_add(struct match_list *list, const char *name, int is_dir)
{
	if (list->count == list->capacity) {
		size_t cap = list->capacity ? list->capacity * 2 : 16;
		if (cap <= list->count || cap > (size_t)-1 / sizeof(*list->items))
			return -1;
		struct sh_match *grown = realloc(list->items, cap * sizeof(*grown));
		if (!grown)
			return -1;
		list->items = grown;
		list->capacity = cap;
	}
	char *copy = strdup(name);
	if (!copy)
		return -1;
	list->items[list->count].name = copy;
	list->items[list->count].is_dir = is_dir;
	list->count++;
	return 0;
}

static int compare_matches(const void *left, const void *right)
{
	const struct sh_match *a = left;
	const struct sh_match *b = right;

	return strcmp(a->name, b->name);
}

static void match_list_sort_unique(struct match_list *list)
{
	if (list->count < 2)
		return;
	qsort(list->items, list->count, sizeof(*list->items), compare_matches);
	size_t dst = 1;
	for (size_t i = 1; i < list->count; i++) {
		if (!strcmp(list->items[i].name, list->items[dst - 1].name)) {
			free(list->items[i].name);
			continue;
		}
		list->items[dst++] = list->items[i];
	}
	list->count = dst;
}

static int is_operator(char ch)
{
	return ch == '|' || ch == '<' || ch == '>';
}

static int needs_shell_quote(const char *text)
{
	for (const char *p = text; *p; p++) {
		if (*p == ' ' || *p == '\t' || is_operator(*p) ||
		    *p == '\'' || *p == '"')
			return 1;
	}
	return 0;
}

/* 与 sh_parse.c 保持一致的词法边界，定位光标所在的当前词及是否处于命令位。 */
static void analyze_cursor(const char *line, size_t cursor, struct token_info *info)
{
	char quote = 0;
	int in_word = 0;
	int cmd_pos = 1;
	int after_redir = 0;
	size_t start = cursor;

	for (size_t i = 0; i < cursor; i++) {
		char ch = line[i];

		if (quote) {
			if (ch == quote)
				quote = 0;
			continue;
		}
		if (ch == '\'' || ch == '"') {
			if (!in_word) {
				start = i;
				in_word = 1;
			}
			quote = ch;
		} else if (ch == ' ' || ch == '\t') {
			if (in_word) {
				if (after_redir)
					after_redir = 0;
				else if (cmd_pos)
					cmd_pos = 0;
				in_word = 0;
			}
		} else if (is_operator(ch)) {
			if (in_word) {
				if (after_redir)
					after_redir = 0;
				else if (cmd_pos)
					cmd_pos = 0;
				in_word = 0;
			}
			if (ch == '|') {
				cmd_pos = 1;
				after_redir = 0;
			} else {
				after_redir = 1;
			}
		} else if (!in_word) {
			start = i;
			in_word = 1;
		}
	}

	info->start = in_word ? start : cursor;
	info->is_cmd = cmd_pos && !after_redir;
	info->open_quote = quote;
	info->had_quote = 0;
}

static char *unquote_token(const char *line, size_t start, size_t end, int *had_quote)
{
	char *word = malloc(end - start + 1);
	size_t dst = 0;
	char quote = 0;

	if (!word)
		return NULL;
	*had_quote = 0;
	for (size_t i = start; i < end; i++) {
		char ch = line[i];
		if (quote) {
			if (ch == quote)
				quote = 0;
			else
				word[dst++] = ch;
		} else if (ch == '\'' || ch == '"') {
			quote = ch;
			*had_quote = 1;
		} else {
			word[dst++] = ch;
		}
	}
	word[dst] = '\0';
	return word;
}

static int entry_is_dir(DIR *dir, const struct dirent *ent)
{
	struct stat st;

	if (ent->d_type == DT_DIR)
		return 1;
	if (ent->d_type != DT_UNKNOWN)
		return 0;
	if (fstatat(dirfd(dir), ent->d_name, &st, 0) == 0 && S_ISDIR(st.st_mode))
		return 1;
	return 0;
}

static int collect_dir_matches(const char *dir_path, const char *prefix,
			       int skip_dirs, struct match_list *list)
{
	DIR *dir = opendir(dir_path);
	struct dirent *ent;
	size_t prefix_len = strlen(prefix);
	int show_hidden = prefix[0] == '.';

	if (!dir)
		return 0;
	while ((ent = readdir(dir)) != NULL) {
		if (!show_hidden && ent->d_name[0] == '.')
			continue;
		if (strncmp(ent->d_name, prefix, prefix_len) != 0)
			continue;
		int is_dir = entry_is_dir(dir, ent);
		if (skip_dirs && is_dir)
			continue;
		if (match_list_add(list, ent->d_name, is_dir) < 0) {
			closedir(dir);
			return -1;
		}
	}
	closedir(dir);
	return 0;
}

static int collect_command_matches(const char *prefix, struct match_list *list)
{
	size_t prefix_len = strlen(prefix);
	const char *path = getenv("PATH");

	if (strncmp("cd", prefix, prefix_len) == 0) {
		if (match_list_add(list, "cd", 0) < 0)
			return -1;
	}
	if (!path || !*path)
		path = "/bin";
	for (;;) {
		const char *sep = strchr(path, ':');
		size_t dir_len = sep ? (size_t)(sep - path) : strlen(path);
		char *dir_path = dir_len ? strndup(path, dir_len) : strdup(".");
		if (!dir_path)
			return -1;
		int err = collect_dir_matches(dir_path, prefix, 1, list);
		free(dir_path);
		if (err < 0)
			return -1;
		if (!sep)
			break;
		path = sep + 1;
	}
	match_list_sort_unique(list);
	return 0;
}

static char *copy_open_dir(const char *word, size_t slash_pos)
{
	size_t end = slash_pos;

	while (end > 0 && word[end - 1] == '/')
		end--;
	if (end == 0)
		return strdup("/");
	return strndup(word, slash_pos);
}

static char choose_quote(char preferred, const char *text)
{
	if (preferred && !strchr(text, preferred))
		return preferred;
	if (!strchr(text, '"'))
		return '"';
	if (!strchr(text, '\''))
		return '\'';
	return 0;
}

static char *format_replacement(const char *display_dir, const char *name,
				size_t name_len, int is_dir, int single_match,
				int next_is_space, char open_quote)
{
	size_t dir_len = strlen(display_dir);
	char *full = malloc(dir_len + name_len + 1);
	if (!full)
		return NULL;
	memcpy(full, display_dir, dir_len);
	memcpy(full + dir_len, name, name_len);
	full[dir_len + name_len] = '\0';

	int use_quote = open_quote != 0 || needs_shell_quote(full);
	char q = use_quote ? choose_quote(open_quote, full) : 0;
	int close_quote = q && single_match && !is_dir;
	int add_slash = single_match && is_dir;
	int add_space = single_match && !is_dir && !next_is_space;

	size_t full_len = dir_len + name_len;
	size_t rep_len = full_len + (q ? 1 : 0) + (close_quote ? 1 : 0) +
			 (add_slash ? 1 : 0) + (add_space ? 1 : 0);
	char *rep = malloc(rep_len + 1);
	if (!rep) {
		free(full);
		return NULL;
	}
	size_t pos = 0;
	if (q)
		rep[pos++] = q;
	memcpy(rep + pos, full, full_len);
	pos += full_len;
	if (add_slash)
		rep[pos++] = '/';
	if (close_quote)
		rep[pos++] = q;
	if (add_space)
		rep[pos++] = ' ';
	rep[pos] = '\0';
	free(full);
	return rep;
}

static size_t common_prefix_len(const char *a, const char *b)
{
	size_t i = 0;

	while (a[i] && b[i] && a[i] == b[i])
		i++;
	return i;
}

static int set_unchanged_line(const char *line, size_t len, size_t cursor,
			      struct sh_completion *out)
{
	char *copy = malloc(len + 1);

	if (!copy)
		return -1;
	if (len)
		memcpy(copy, line, len);
	copy[len] = '\0';
	out->line = copy;
	out->len = len;
	out->cursor = cursor;
	return 0;
}

int complete_line(const char *line, size_t len, size_t cursor,
		  size_t max_len, struct sh_completion *out)
{
	struct token_info info;
	struct match_list list = { 0 };
	char *word = NULL;
	char *dir_path = NULL;
	char *display_dir = NULL;
	char *replacement = NULL;
	const char *base_prefix = NULL;

	*out = (struct sh_completion){ 0 };
	if (cursor > len)
		cursor = len;
	analyze_cursor(line, cursor, &info);
	word = unquote_token(line, info.start, cursor, &info.had_quote);
	if (!word)
		return -1;

	/* 空命令行或管道后空命令位不展开，保留空白行 Tab 为无操作。 */
	if (info.is_cmd && word[0] == '\0' && !info.had_quote) {
		free(word);
		return set_unchanged_line(line, len, cursor, out);
	}

	int err;
	if (info.is_cmd && !strchr(word, '/')) {
		display_dir = strdup("");
		base_prefix = word;
		if (!display_dir)
			goto nomem;
		err = collect_command_matches(base_prefix, &list);
	} else {
		const char *slash = strrchr(word, '/');
		if (!slash) {
			dir_path = strdup(".");
			display_dir = strdup("");
			base_prefix = word;
		} else {
			size_t pos = (size_t)(slash - word);
			dir_path = copy_open_dir(word, pos);
			display_dir = strndup(word, pos + 1);
			base_prefix = slash + 1;
		}
		if (!dir_path || !display_dir)
			goto nomem;
		err = collect_dir_matches(dir_path, base_prefix, 0, &list);
		if (!err)
			match_list_sort_unique(&list);
	}
	if (err < 0)
		goto nomem;

	if (list.count == 0) {
		if (set_unchanged_line(line, len, cursor, out) < 0)
			goto nomem;
		goto done;
	}

	if (list.count == 1) {
		int next_is_space = cursor < len &&
				    (line[cursor] == ' ' || line[cursor] == '\t');
		replacement = format_replacement(display_dir, list.items[0].name,
						 strlen(list.items[0].name),
						 list.items[0].is_dir, 1,
						 next_is_space, info.open_quote);
		if (!replacement)
			goto nomem;
	} else {
		size_t lcp = common_prefix_len(list.items[0].name,
					       list.items[list.count - 1].name);
		if (lcp > strlen(base_prefix)) {
			replacement = format_replacement(display_dir, list.items[0].name,
							 lcp, 0, 0, 0, info.open_quote);
			if (!replacement)
				goto nomem;
		}
	}

	if (replacement) {
		size_t rep_len = strlen(replacement);
		size_t tail_len = len - cursor;
		size_t new_len = info.start + rep_len + tail_len;
		if (new_len <= max_len) {
			char *buf = malloc(new_len + 1);
			if (!buf)
				goto nomem;
			if (info.start)
				memcpy(buf, line, info.start);
			memcpy(buf + info.start, replacement, rep_len);
			if (tail_len)
				memcpy(buf + info.start + rep_len, line + cursor, tail_len);
			buf[new_len] = '\0';
			out->line = buf;
			out->len = new_len;
			out->cursor = info.start + rep_len;
		} else if (set_unchanged_line(line, len, cursor, out) < 0) {
			goto nomem;
		}
	} else if (set_unchanged_line(line, len, cursor, out) < 0) {
		goto nomem;
	}

	out->matches = list.items;
	out->count = list.count;
	list.items = NULL;
	list.count = 0;

done:
	free(replacement);
	free(display_dir);
	free(dir_path);
	free(word);
	return 0;

nomem:
	free(replacement);
	free(display_dir);
	free(dir_path);
	free(word);
	match_list_free(&list);
	free_completion(out);
	return -1;
}

static size_t terminal_width(int fd)
{
	const char *columns = getenv("COLUMNS");
	struct winsize size;

	if (columns && *columns) {
		char *end;
		long value = strtol(columns, &end, 10);
		if (!*end && value > 0)
			return (size_t)value;
	}
	if (ioctl(fd, TIOCGWINSZ, &size) == 0 && size.ws_col)
		return size.ws_col;
	return DEFAULT_WIDTH;
}

static int emit_spaces(int fd, size_t count)
{
	static const char spaces[] = "                                ";

	while (count) {
		size_t chunk = count < sizeof(spaces) - 1 ? count : sizeof(spaces) - 1;
		if (write_all(fd, spaces, chunk) < 0)
			return -1;
		count -= chunk;
	}
	return 0;
}

static size_t match_display_len(const struct sh_match *m)
{
	return strlen(m->name) + (m->is_dir ? 1 : 0);
}

static void compute_column_widths(const struct sh_match *matches, size_t count,
				  size_t rows, size_t *widths, size_t *total)
{
	size_t cols = (count + rows - 1) / rows;
	size_t sum = 0;

	for (size_t col = 0; col < cols; col++) {
		size_t w = 0;
		size_t end = (col + 1) * rows;
		if (end > count)
			end = count;
		for (size_t i = col * rows; i < end; i++) {
			size_t len = match_display_len(&matches[i]);
			if (len > w)
				w = len;
		}
		widths[col] = w;
		sum += w;
		if (col + 1 < cols)
			sum += COLUMN_GAP;
	}
	*total = sum;
}

int print_completion_matches(int fd, const struct sh_completion *comp)
{
	if (!comp || !comp->count)
		return 0;
	if (write_all(fd, "\n", 1) < 0)
		return -1;

	size_t width = terminal_width(fd);
	size_t *widths = malloc(comp->count * sizeof(*widths));
	if (!widths) {
		for (size_t i = 0; i < comp->count; i++) {
			if (write_all(fd, comp->matches[i].name, strlen(comp->matches[i].name)) < 0)
				return -1;
			if (comp->matches[i].is_dir && write_all(fd, "/", 1) < 0)
				return -1;
			if (write_all(fd, "\n", 1) < 0)
				return -1;
		}
		return 0;
	}

	size_t rows = 1;
	for (; rows < comp->count; rows++) {
		size_t total;
		compute_column_widths(comp->matches, comp->count, rows, widths, &total);
		if (total <= width)
			break;
	}
	if (rows == comp->count) {
		size_t total;
		compute_column_widths(comp->matches, comp->count, rows, widths, &total);
	}

	int status = 0;
	for (size_t row = 0; row < rows && !status; row++) {
		size_t last = (comp->count - 1 - row) / rows;
		for (size_t col = 0; col <= last; col++) {
			const struct sh_match *m = &comp->matches[col * rows + row];
			size_t name_len = strlen(m->name);
			size_t disp_len = name_len + (m->is_dir ? 1 : 0);

			if (write_all(fd, m->name, name_len) < 0 ||
			    (m->is_dir && write_all(fd, "/", 1) < 0)) {
				status = -1;
				break;
			}
			if (col < last &&
			    emit_spaces(fd, widths[col] - disp_len + COLUMN_GAP) < 0) {
				status = -1;
				break;
			}
		}
		if (!status && write_all(fd, "\n", 1) < 0)
			status = -1;
	}
	free(widths);
	return status;
}
