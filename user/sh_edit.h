#ifndef MINUX_SH_EDIT_H
#define MINUX_SH_EDIT_H

#define SH_PROMPT "minux$ "

/* 1 表示取得一行，0 表示 EOF，-1 表示终端出错，2 表示已报告错误并丢弃该行。 */
int sh_readline(char **out);

#endif
