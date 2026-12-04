#include <stdlib.h>
#include <unistd.h>
#include "sh_parse.h"

void free_pipeline(struct pipeline *pipeline)
{
	for (size_t i = 0; i < pipeline->count; i++) {
		free(pipeline->commands[i].argv);
		free(pipeline->commands[i].redirects);
	}
	free(pipeline->commands);
	*pipeline = (struct pipeline){ 0 };
}

static struct command *add_command(struct pipeline *pipeline)
{
	if (pipeline->count == pipeline->capacity) {
		size_t cap = pipeline->capacity ? pipeline->capacity * 2 : 2;
		if (cap <= pipeline->count || cap > (size_t)-1 / sizeof(*pipeline->commands))
			return NULL;
		struct command *grown = realloc(pipeline->commands, cap * sizeof(*grown));
		if (!grown)
			return NULL;
		pipeline->commands = grown;
		pipeline->capacity = cap;
	}
	struct command *cmd = &pipeline->commands[pipeline->count++];
	*cmd = (struct command){ 0 };
	return cmd;
}

static int push_arg(struct command *cmd, char *word)
{
	if (cmd->argc + 2 > cmd->argv_cap) {
		size_t cap = cmd->argv_cap ? cmd->argv_cap * 2 : 8;
		if (cap < cmd->argc + 2 || cap > (size_t)-1 / sizeof(*cmd->argv))
			return -1;
		char **grown = realloc(cmd->argv, cap * sizeof(*cmd->argv));
		if (!grown)
			return -1;
		cmd->argv = grown;
		cmd->argv_cap = cap;
	}
	cmd->argv[cmd->argc++] = word;
	cmd->argv[cmd->argc] = NULL;
	return 0;
}

static int push_redirect(struct command *cmd, int target, int append, char *path)
{
	if (cmd->nredirects == cmd->redirects_cap) {
		size_t cap = cmd->redirects_cap ? cmd->redirects_cap * 2 : 4;
		if (cap <= cmd->nredirects || cap > (size_t)-1 / sizeof(*cmd->redirects))
			return -1;
		struct redirect *grown = realloc(cmd->redirects, cap * sizeof(*grown));
		if (!grown)
			return -1;
		cmd->redirects = grown;
		cmd->redirects_cap = cap;
	}
	cmd->redirects[cmd->nredirects++] = (struct redirect){ target, append, path };
	return 0;
}

static int is_operator(char ch)
{
	return ch == '|' || ch == '<' || ch == '>';
}

/* 就地去掉引号。读指针停在分隔符，调用者取走分隔符后才能写入词尾。 */
static char *scan_word(char **cursor)
{
	char *src = *cursor, *dst = src;
	char quote = 0;

	while (*src) {
		char ch = *src;
		if (quote) {
			if (ch == quote)
				quote = 0;
			else
				*dst++ = ch;
		} else if (ch == '\'' || ch == '"') {
			quote = ch;
		} else if (ch == ' ' || ch == '\t' || is_operator(ch)) {
			break;
		} else {
			*dst++ = ch;
		}
		src++;
	}
	*cursor = src;
	return quote ? NULL : dst;
}

enum redir_op {
	REDIR_NONE = 0,
	REDIR_IN,
	REDIR_OUT,
	REDIR_APPEND,
};

const char *parse_line(char *line, struct pipeline *pipeline)
{
	struct command *cmd = NULL;
	enum redir_op pending = REDIR_NONE;

	while (*line) {
		if (*line == ' ' || *line == '\t') {
			line++;
			continue;
		}
		if (!cmd) {
			cmd = add_command(pipeline);
			if (!cmd)
				return "sh: out of memory\n";
		}
		char *word = line;
		char *end = scan_word(&line);
		if (!end)
			return "sh: unmatched quote\n";
		/* 空引号消耗输入，但产生长度为零的单词。 */
		int has_word = line != word;
		char separator = *line;
		int append_sep = 0;
		if (separator) {
			line++;
			if (separator == '>' && *line == '>') {
				append_sep = 1;
				line++;
			}
		}
		*end = '\0';
		if (has_word) {
			if (pending != REDIR_NONE) {
				int fd = pending == REDIR_IN ? STDIN_FILENO : STDOUT_FILENO;
				int append = pending == REDIR_APPEND;
				if (push_redirect(cmd, fd, append, word) < 0)
					return "sh: out of memory\n";
				pending = REDIR_NONE;
			} else if (push_arg(cmd, word) < 0) {
				return "sh: out of memory\n";
			}
		}
		if (!is_operator(separator))
			continue;
		if (pending != REDIR_NONE)
			return "sh: missing redirection path\n";
		if (separator == '|') {
			if (!cmd->argc)
				return "sh: invalid pipeline\n";
			cmd = NULL;
		} else if (separator == '<') {
			pending = REDIR_IN;
		} else {
			pending = append_sep ? REDIR_APPEND : REDIR_OUT;
		}
	}
	if (pending != REDIR_NONE)
		return "sh: missing redirection path\n";
	if (pipeline->count && (!cmd || !cmd->argc))
		return "sh: missing command\n";
	return NULL;
}
