#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "sh_complete.h"
#include "sh_edit.h"

#define LINE_MAX 511
#define HISTORY_SIZE 16
#define EDIT_PROMPT SH_PROMPT "\0337"
#define CTRL_C 3
#define CTRL_D 4

struct line {
	char text[LINE_MAX + 1];
	size_t len, cursor;
};

static struct line history[HISTORY_SIZE];
static size_t history_end;

static int emit(const char *s)
{
	return write_all(STDERR_FILENO, s, strlen(s));
}

/* 提示符后用 DECSC 记录起点。重放前缀即可定位，不必猜测字符显示宽度。 */
static void position(const struct line *line)
{
	emit("\0338");
	write_all(STDERR_FILENO, line->text, line->cursor);
}

static void redraw(const struct line *line)
{
	emit("\0338");
	write_all(STDERR_FILENO, line->text, line->len);
	emit("\033[K");
	if (line->cursor != line->len)
		position(line);
}

static size_t next_char(const struct line *line, size_t pos)
{
	unsigned char ch = line->text[pos];
	size_t n = 1;

	if (ch >= 0xc2 && ch <= 0xdf)
		n = 2;
	else if (ch >= 0xe0 && ch <= 0xef)
		n = 3;
	else if (ch >= 0xf0 && ch <= 0xf4)
		n = 4;
	if (pos + n > line->len)
		return pos + 1;
	for (size_t i = 1; i < n; i++)
		if ((line->text[pos + i] & 0xc0) != 0x80)
			return pos + 1;
	return pos + n;
}

static size_t previous_char(const struct line *line)
{
	size_t pos = line->cursor - 1;
	while (pos && line->cursor - pos < 4 && (line->text[pos] & 0xc0) == 0x80)
		pos--;
	return next_char(line, pos) == line->cursor ? pos : line->cursor - 1;
}

static void erase(struct line *line)
{
	if (!line->cursor)
		return;
	size_t old = line->cursor;
	size_t pos = previous_char(line);
	memmove(line->text + pos, line->text + old, line->len - old);
	line->len -= old - pos;
	line->cursor = pos;
	if (pos == line->len && old == pos + 1 && (unsigned char)line->text[pos] < 0x80)
		emit("\b \b");
	else
		redraw(line);
}

static void insert(struct line *line, char ch)
{
	if (line->len == LINE_MAX)
		return;
	char *p = line->text + line->cursor;
	memmove(p + 1, p, line->len - line->cursor);
	*p = ch;
	line->len++;
	line->cursor++;
	if (line->cursor == line->len)
		write_all(STDERR_FILENO, &ch, 1);
	else
		redraw(line);
}

static void complete(struct line *line)
{
	struct sh_completion comp;

	if (complete_line(line->text, line->len, line->cursor, LINE_MAX, &comp) < 0)
		return;
	int append = line->cursor == line->len && comp.cursor == comp.len &&
		     comp.len >= line->len && !memcmp(line->text, comp.line, line->len);
	size_t old_len = line->len;
	memcpy(line->text, comp.line, comp.len);
	line->len = comp.len;
	line->cursor = comp.cursor;
	if (comp.count > 1) {
		print_completion_matches(STDERR_FILENO, &comp);
		emit(EDIT_PROMPT);
		write_all(STDERR_FILENO, line->text, line->len);
		if (line->cursor != line->len)
			position(line);
	} else if (append) {
		write_all(STDERR_FILENO, line->text + old_len, line->len - old_len);
	} else if (comp.count) {
		redraw(line);
	}
	free_completion(&comp);
}

enum { UP = 256, DOWN, RIGHT, LEFT };

/* 每次只取一个字节，命令后的输入留给前台作业。识别 CSI 和 SS3 方向键。 */
static int read_key(void)
{
	enum { PLAIN, ESC, ARROW, SKIP } state = PLAIN;

	for (;;) {
		unsigned char ch;
		ssize_t n = read(STDIN_FILENO, &ch, 1);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return n ? -1 : CTRL_D;
		if (ch == '\033') {
			state = ESC;
			continue;
		}
		if (state == ESC && (ch == '[' || ch == 'O')) {
			state = ARROW;
			continue;
		}
		if (state == ARROW || state == SKIP) {
			if (ch >= 0x20 && ch <= 0x3f) {
				state = SKIP;
				continue;
			}
			if (state == ARROW && ch >= 'A' && ch <= 'D')
				return UP + ch - 'A';
			if (ch >= 0x40 && ch <= 0x7e) {
				state = PLAIN;
				continue;
			}
		}
		return ch;
	}
}

static int edit_line(struct line *line)
{
	struct line draft;
	size_t back = 0;

	if (emit(EDIT_PROMPT) < 0)
		return -1;
	for (;;) {
		int key = read_key();
		switch (key) {
		case -1:
			return -1;
		case CTRL_C:
			if (emit("^C\n" EDIT_PROMPT) < 0)
				return -1;
			back = line->len = line->cursor = 0;
			break;
		case CTRL_D:
		case '\r':
		case '\n':
			if (key == CTRL_D && !line->len)
				return 0;
			write_all(STDERR_FILENO, line->text + line->cursor, line->len - line->cursor);
			emit("\n");
			line->text[line->len] = '\0';
			line->cursor = line->len;
			return 1;
		case UP:
			if (back == HISTORY_SIZE || back == history_end)
				break;
			if (!back)
				draft = *line;
			back++;
			*line = history[(history_end - back) % HISTORY_SIZE];
			redraw(line);
			break;
		case DOWN:
			if (back) {
				back--;
				*line = back ? history[(history_end - back) % HISTORY_SIZE] : draft;
				redraw(line);
			}
			break;
		case LEFT:
			if (line->cursor) {
				line->cursor = previous_char(line);
				position(line);
			}
			break;
		case RIGHT:
			if (line->cursor < line->len) {
				size_t end = next_char(line, line->cursor);
				write_all(STDERR_FILENO, line->text + line->cursor, end - line->cursor);
				line->cursor = end;
			}
			break;
		case '\b':
		case 0x7f:
			erase(line);
			break;
		case '\t':
			complete(line);
			break;
		default:
			insert(line, key);
		}
	}
}

int sh_readline(char **out)
{
	unsigned int saved, mode = MINUX_TTY_RAW_NOISIG;
	struct line line = { 0 };

	if (ioctl(STDIN_FILENO, TIOCGMODE, &saved) < 0 ||
	    ioctl(STDIN_FILENO, TIOCSMODE, &mode) < 0)
		return -1;
	int result = edit_line(&line);
	if (ioctl(STDIN_FILENO, TIOCSMODE, &saved) < 0)
		return -1;
	if (result <= 0)
		return result;
	if (memchr(line.text, '\0', line.len)) {
		emit("sh: NUL in command line\n");
		return 2;
	}
	*out = strdup(line.text);
	if (!*out) {
		emit("sh: out of memory\n");
		return 2;
	}
	if (strspn(line.text, " \t") < line.len)
		history[history_end++ % HISTORY_SIZE] = line;
	return 1;
}
