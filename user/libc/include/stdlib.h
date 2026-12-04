#ifndef MINUX_USER_STDLIB_H
#define MINUX_USER_STDLIB_H

#include <stddef.h>

void *malloc(size_t size);
void free(void *ptr);
void *realloc(void *ptr, size_t size);
char *getenv(const char *name);
_Noreturn void exit(int status);

#endif
