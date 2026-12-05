#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define TEXT_ROWS 23
#define SCREEN_ROWS 24
#define DEFAULT_COLS 80
#define TAB_WIDTH 8
#define MAX_COLS 160
#define COMMAND_SIZE 64
#define STATUS_SIZE 192
#define RENDER_SIZE 16384

enum editor_mode {
	MODE_NORMAL,
	MODE_INSERT,
	MODE_COMMAND,
};

enum escape_state {
	ESCAPE_NONE,
	ESCAPE_GOT,
	ESCAPE_CSI,
};

struct editor {
	const char *path;
	char *data;
	size_t len;
	size_t cap;
	size_t cur;
	size_t preferred_col;
	size_t top;
	size_t left;
	size_t cols;
	enum editor_mode mode;
	enum editor_mode escape_mode;
	enum escape_state escape;
	char command[COMMAND_SIZE];
	size_t command_len;
	char status[STATUS_SIZE];
	char render[RENDER_SIZE];
	size_t render_len;
	int dirty;
	unsigned int old_tty_mode;
};

static struct editor editor;

static int emit(const char *data, size_t len)
{
	if (len > sizeof(editor.render) - editor.render_len)
		return -1;
	memcpy(editor.render + editor.render_len, data, len);
	editor.render_len += len;
	return 0;
}

static int emit_cursor(size_t row, size_t col)
{
	char sequence[48];
	int len = snprintf(sequence, sizeof(sequence), "\033[%zu;%zuH", row, col);

	if (len < 0 || (size_t)len >= sizeof(sequence))
		return -1;
	return emit(sequence, len);
}

static size_t line_start(size_t pos)
{
	while (pos > 0 && editor.data[pos - 1] != '\n')
		pos--;
	return pos;
}

static size_t line_end(size_t pos)
{
	while (pos < editor.len && editor.data[pos] != '\n')
		pos++;
	return pos;
}

static size_t next_visual_col(size_t col, unsigned char ch)
{
	if (ch == '\t')
		return col + TAB_WIDTH - col % TAB_WIDTH;
	return col + 1;
}

static size_t visual_col(size_t start, size_t end)
{
	size_t col = 0;

	for (size_t pos = start; pos < end; pos++)
		col = next_visual_col(col, editor.data[pos]);
	return col;
}

static size_t position_at_visual_col(size_t start, size_t end, size_t target)
{
	size_t pos = start;
	size_t col = 0;

	while (pos < end && col < target) {
		size_t next = next_visual_col(col, editor.data[pos]);

		if (next > target)
			break;
		col = next;
		pos++;
	}
	return pos;
}

static size_t current_col(void)
{
	return visual_col(line_start(editor.cur), editor.cur);
}

static size_t line_offset(size_t target)
{
	size_t pos = 0;
	size_t line = 0;

	while (pos < editor.len && line < target) {
		if (editor.data[pos++] == '\n')
			line++;
	}
	return pos;
}

static void current_position(size_t *line, size_t *col)
{
	*line = 0;
	for (size_t i = 0; i < editor.cur; i++) {
		if (editor.data[i] == '\n')
			(*line)++;
	}
	*col = current_col();
}

static void move_left(void)
{
	if (editor.cur > 0)
		editor.cur--;
	editor.preferred_col = current_col();
}

static void move_right(void)
{
	if (editor.cur < editor.len)
		editor.cur++;
	editor.preferred_col = current_col();
}

static void move_up(void)
{
	size_t start = line_start(editor.cur);

	if (start == 0)
		return;
	size_t previous_end = start - 1;
	size_t previous_start = line_start(previous_end);

	editor.cur = position_at_visual_col(previous_start, previous_end,
		editor.preferred_col);
}

static void move_down(void)
{
	size_t end = line_end(editor.cur);

	if (end == editor.len)
		return;
	size_t next_start = end + 1;
	size_t next_end = line_end(next_start);

	editor.cur = position_at_visual_col(next_start, next_end,
		editor.preferred_col);
}

static int reserve(size_t needed)
{
	if (needed <= editor.cap)
		return 0;
	size_t cap = editor.cap ? editor.cap : 1024;

	while (cap < needed) {
		if (cap > (size_t)-1 / 2) {
			cap = needed;
			break;
		}
		cap *= 2;
	}
	char *grown = realloc(editor.data, cap);

	if (!grown)
		return -1;
	editor.data = grown;
	editor.cap = cap;
	return 0;
}

static int load_file(void)
{
	int fd = open(editor.path, O_RDONLY);

	if (fd < 0) {
		if (errno == ENOENT) {
			strlcpy(editor.status, "[New File]", sizeof(editor.status));
			return 0;
		}
		return -1;
	}
	for (;;) {
		char buf[512];
		ssize_t count = read(fd, buf, sizeof(buf));

		if (count < 0) {
			if (errno == EINTR)
				continue;
			int error = errno;
			close(fd);
			errno = error;
			return -1;
		}
		if (!count)
			break;
		if (reserve(editor.len + (size_t)count)) {
			close(fd);
			errno = ENOMEM;
			return -1;
		}
		memcpy(editor.data + editor.len, buf, count);
		editor.len += count;
	}
	if (close(fd) < 0)
		return -1;
	return 0;
}

static void show_error(const char *operation, int error)
{
	snprintf(editor.status, sizeof(editor.status), "%s: %s",
		 operation, strerror(error));
}

static int save_file(void)
{
	int fd = open(editor.path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	int error = 0;

	if (fd < 0) {
		show_error("open failed", errno);
		return -1;
	}
	if (editor.len && write_all(fd, editor.data, editor.len) < 0)
		error = errno;
	if (close(fd) < 0 && !error)
		error = errno;
	if (error) {
		show_error("write failed", error);
		return -1;
	}
	editor.dirty = 0;
	snprintf(editor.status, sizeof(editor.status), "%zu bytes written", editor.len);
	return 0;
}

static void insert_byte(char ch)
{
	if (reserve(editor.len + 1)) {
		strlcpy(editor.status, "out of memory", sizeof(editor.status));
		return;
	}
	memmove(editor.data + editor.cur + 1, editor.data + editor.cur,
		editor.len - editor.cur);
	editor.data[editor.cur++] = ch;
	editor.len++;
	editor.dirty = 1;
	editor.preferred_col = current_col();
	editor.status[0] = '\0';
}

static void backspace(void)
{
	if (!editor.cur)
		return;
	memmove(editor.data + editor.cur - 1, editor.data + editor.cur,
		editor.len - editor.cur);
	editor.cur--;
	editor.len--;
	editor.dirty = 1;
	editor.preferred_col = current_col();
	editor.status[0] = '\0';
}

static int emit_status_line(void)
{
	char line[STATUS_SIZE + COMMAND_SIZE + 2];

	if (editor.mode == MODE_COMMAND) {
		line[0] = ':';
		memcpy(line + 1, editor.command, editor.command_len);
		line[editor.command_len + 1] = '\0';
	} else if (editor.status[0]) {
		strlcpy(line, editor.status, sizeof(line));
	} else {
		snprintf(line, sizeof(line), "%s%s%s", editor.path,
			 editor.dirty ? " [+]" : "",
			 editor.mode == MODE_INSERT ? "  -- INSERT --" : "");
	}
	size_t len = strnlen(line, editor.cols);

	if (emit("\033[7m", 4) || emit(line, len) || emit("\033[0m", 4))
		return -1;
	return 0;
}

static int render(void)
{
	size_t cursor_line, cursor_col;
	size_t line_count = 1;

	current_position(&cursor_line, &cursor_col);
	for (size_t i = 0; i < editor.len; i++) {
		if (editor.data[i] == '\n')
			line_count++;
	}
	if (cursor_line < editor.top)
		editor.top = cursor_line;
	else if (cursor_line >= editor.top + TEXT_ROWS)
		editor.top = cursor_line - TEXT_ROWS + 1;
	if (cursor_col < editor.left)
		editor.left = cursor_col;
	else if (cursor_col >= editor.left + editor.cols)
		editor.left = cursor_col - editor.cols + 1;

	editor.render_len = 0;
	if (emit("\033[?25l", 6))
		return -1;
	size_t pos = line_offset(editor.top);
	for (size_t screen_line = 0; screen_line < TEXT_ROWS; screen_line++) {
		size_t file_line = editor.top + screen_line;

		if (emit_cursor(screen_line + 1, 1) || emit("\033[2K", 4))
			return -1;
		if (file_line >= line_count) {
			if (emit("~", 1))
				return -1;
			continue;
		}
		size_t end = line_end(pos);
		char display[MAX_COLS];
		size_t used = 0;
		size_t col = 0;

		for (size_t p = pos; p < end && used < editor.cols; p++) {
			unsigned char ch = editor.data[p];
			unsigned char shown = ch;
			size_t width = 1;

			if (ch == '\t') {
				shown = ' ';
				width = TAB_WIDTH - col % TAB_WIDTH;
			} else if (ch < 32 || ch == 127) {
				shown = '?';
			}
			for (size_t i = 0; i < width && used < editor.cols; i++, col++) {
				if (col >= editor.left)
					display[used++] = shown;
			}
		}
		if (used && emit(display, used))
			return -1;
		pos = end < editor.len ? end + 1 : end;
	}
	if (emit_cursor(SCREEN_ROWS, 1) || emit("\033[2K", 4) || emit_status_line())
		return -1;

	size_t output_row = cursor_line - editor.top + 1;
	size_t output_col = cursor_col - editor.left + 1;

	if (editor.mode == MODE_COMMAND) {
		output_row = SCREEN_ROWS;
		output_col = editor.command_len + 2;
	}
	if (output_col > editor.cols)
		output_col = editor.cols;
	if (emit_cursor(output_row, output_col) || emit("\033[?25h", 6))
		return -1;
	return write_all(STDOUT_FILENO, editor.render, editor.render_len);
}

static void execute_command(int *quit)
{
	editor.command[editor.command_len] = '\0';
	editor.mode = MODE_NORMAL;
	if (!strcmp(editor.command, "w")) {
		save_file();
	} else if (!strcmp(editor.command, "q")) {
		if (editor.dirty) {
			strlcpy(editor.status, "unsaved changes (use :q! or :w)",
				sizeof(editor.status));
		} else {
			*quit = 1;
		}
	} else if (!strcmp(editor.command, "wq")) {
		if (!save_file())
			*quit = 1;
	} else if (!strcmp(editor.command, "q!")) {
		*quit = 1;
	} else {
		strlcpy(editor.status, "unknown command", sizeof(editor.status));
	}
	editor.command_len = 0;
}

static void command_key(char ch, int *quit)
{
	if (ch == '\r' || ch == '\n') {
		execute_command(quit);
		return;
	}
	if (ch == '\033') {
		editor.mode = MODE_NORMAL;
		editor.command_len = 0;
		return;
	}
	if (ch == '\b' || ch == 0x7f) {
		if (editor.command_len)
			editor.command_len--;
		return;
	}
	if (ch < 32 || ch == 127)
		return;
	if (editor.command_len + 1 >= sizeof(editor.command)) {
		strlcpy(editor.status, "command too long", sizeof(editor.status));
		return;
	}
	editor.command[editor.command_len++] = ch;
}

static void handle_key(char ch, int *quit)
{
	if (editor.mode == MODE_COMMAND) {
		command_key(ch, quit);
		return;
	}
	if (editor.escape == ESCAPE_GOT) {
		if (ch == '[' || ch == 'O') {
			editor.escape = ESCAPE_CSI;
			return;
		}
		editor.escape = ESCAPE_NONE;
	} else if (editor.escape == ESCAPE_CSI) {
		editor.escape = ESCAPE_NONE;
		editor.mode = editor.escape_mode;
		if (ch == 'A')
			move_up();
		else if (ch == 'B')
			move_down();
		else if (ch == 'C')
			move_right();
		else if (ch == 'D')
			move_left();
		return;
	}
	if (ch == '\033') {
		editor.escape_mode = editor.mode;
		editor.escape = ESCAPE_GOT;
		editor.mode = MODE_NORMAL;
		return;
	}
	if (editor.mode == MODE_NORMAL) {
		if (ch == 'i') {
			editor.mode = MODE_INSERT;
			editor.status[0] = '\0';
		} else if (ch == ':') {
			editor.mode = MODE_COMMAND;
			editor.command_len = 0;
			editor.status[0] = '\0';
		}
		return;
	}
	if (ch == '\b' || ch == 0x7f)
		backspace();
	else if (ch == '\r' || ch == '\n')
		insert_byte('\n');
	else if (ch == '\t' || (ch >= 32 && ch != 127))
		insert_byte(ch);
}

int main(int argc, char **argv)
{
	struct winsize size;
	int raw_enabled = 0;
	int status = 0;
	int quit = 0;

	if (argc != 2) {
		write_all(STDERR_FILENO, "usage: vim file\n", 16);
		return 1;
	}
	editor.path = argv[1];
	editor.cols = DEFAULT_COLS;
	editor.mode = MODE_NORMAL;
	if (load_file() < 0) {
		dprintf(STDERR_FILENO, "vim: %s: %s\n", editor.path, strerror(errno));
		return 1;
	}
	if (ioctl(STDIN_FILENO, TIOCGMODE, &editor.old_tty_mode) < 0) {
		perror("vim: TIOCGMODE");
		free(editor.data);
		return 1;
	}
	if (ioctl(STDIN_FILENO, TIOCSMODE, &(unsigned int){ MINUX_TTY_RAW }) < 0) {
		perror("vim: TIOCSMODE");
		free(editor.data);
		return 1;
	}
	raw_enabled = 1;
	if (write_all(STDOUT_FILENO, "\033[?1049h\033[2J\033[H", 15) < 0)
		status = 1;
	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 &&
	    size.ws_col >= 20 && size.ws_col <= MAX_COLS)
		editor.cols = size.ws_col;

	while (!quit && !status) {
		char ch;
		ssize_t count;

		if (render() < 0) {
			status = 1;
			break;
		}
		count = read(STDIN_FILENO, &ch, 1);
		if (count < 0 && errno == EINTR)
			continue;
		if (count != 1) {
			status = 1;
			break;
		}
		handle_key(ch, &quit);
	}
	if (raw_enabled) {
		write_all(STDOUT_FILENO, "\033[0m\033[?25h\033[?1049l", 18);
		if (ioctl(STDIN_FILENO, TIOCSMODE, &editor.old_tty_mode) < 0)
			status = 1;
	}
	free(editor.data);
	return status;
}
