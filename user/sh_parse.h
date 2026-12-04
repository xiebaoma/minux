#ifndef MINUX_USER_SH_PARSE_H
#define MINUX_USER_SH_PARSE_H

#include <stddef.h>

struct redirect {
	int target;
	int append;
	char *path;
};

struct command {
	char **argv;
	size_t argc;
	size_t argv_cap;
	struct redirect *redirects;
	size_t nredirects;
	size_t redirects_cap;
};

struct pipeline {
	struct command *commands;
	size_t count;
	size_t capacity;
};

/* pipeline 从零初始化；argv 和重定向路径借用 line，成功和出错后都要释放列表。 */
const char *parse_line(char *line, struct pipeline *pipeline);
void free_pipeline(struct pipeline *pipeline);

#endif
