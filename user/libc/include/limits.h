#ifndef MINUX_USER_LIMITS_H
#define MINUX_USER_LIMITS_H

#define CHAR_BIT   8
#define SCHAR_MIN  (-128)
#define SCHAR_MAX  127
#define UCHAR_MAX  255

#ifdef __CHAR_UNSIGNED__
#define CHAR_MIN   0
#define CHAR_MAX   UCHAR_MAX
#else
#define CHAR_MIN   SCHAR_MIN
#define CHAR_MAX   SCHAR_MAX
#endif

#define SHRT_MIN   (-__SHRT_MAX__ - 1)
#define SHRT_MAX   __SHRT_MAX__
#define USHRT_MAX  ((unsigned short)(__SHRT_MAX__ * 2U + 1U))

#define INT_MIN    (-__INT_MAX__ - 1)
#define INT_MAX    __INT_MAX__
#define UINT_MAX   ((unsigned int)(__INT_MAX__ * 2U + 1U))

#define LONG_MIN   (-__LONG_MAX__ - 1L)
#define LONG_MAX   __LONG_MAX__
#define ULONG_MAX  ((unsigned long)(__LONG_MAX__ * 2UL + 1UL))

#define LLONG_MIN  (-__LONG_LONG_MAX__ - 1LL)
#define LLONG_MAX  __LONG_LONG_MAX__
#define ULLONG_MAX ((unsigned long long)(__LONG_LONG_MAX__ * 2ULL + 1ULL))

#define SSIZE_MAX  __PTRDIFF_MAX__

#define NAME_MAX   255
#define PATH_MAX   4096
#define LINE_MAX   2048
#define PIPE_BUF   4096
#define MB_LEN_MAX 4

#endif
