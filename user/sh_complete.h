#ifndef MINUX_USER_SH_COMPLETE_H
#define MINUX_USER_SH_COMPLETE_H

#include <stddef.h>

struct sh_match {
	char *name;
	int is_dir;
};

struct sh_completion {
	char *line;
	size_t len;
	size_t cursor;
	struct sh_match *matches;
	size_t count;
};

/*
 * 对 line[0..len) 中光标 cursor 处的当前词执行路径或命令补全。
 * out 由调用者清零或在内部重置；成功返回 0，内存不足返回 -1。
 * 无论 matches 数量多少，成功返回后都需要调用 free_completion(out)。
 */
int complete_line(const char *line, size_t len, size_t cursor,
		  size_t max_len, struct sh_completion *out);
void free_completion(struct sh_completion *comp);
int print_completion_matches(int fd, const struct sh_completion *comp);

#endif
