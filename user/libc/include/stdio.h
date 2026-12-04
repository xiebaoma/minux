#ifndef MINUX_USER_STDIO_H
#define MINUX_USER_STDIO_H

#include <stdarg.h>

#define EOF (-1)
#define BUFSIZ 4096

#ifndef SEEK_SET
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#endif

/* 当前只提供无缓冲的标准输出流和标准错误流。 */
typedef struct minux_file FILE;
extern FILE *stdout;
extern FILE *stderr;

/* 支持 %u、%zu、%s 和 %%。遇到其他转换时返回 EOF 并设置 EINVAL。 */
int printf(const char *format, ...) __attribute__((format(printf, 1, 2)));
int fprintf(FILE *stream, const char *format, ...) __attribute__((format(printf, 2, 3)));
int vfprintf(FILE *stream, const char *format, va_list args)
	__attribute__((format(printf, 2, 0)));
int fputc(int c, FILE *stream);
int putchar(int c);
int fputs(const char *text, FILE *stream);
int fflush(FILE *stream);
int ferror(FILE *stream);
int fclose(FILE *stream);
int rename(const char *oldpath, const char *newpath);
int renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath);
int renameat2(int olddirfd, const char *oldpath, int newdirfd, const char *newpath,
	      unsigned int flags);
int remove(const char *path);
void perror(const char *prefix);

#endif
