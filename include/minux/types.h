/*
 * Freestanding kernel primitive types (the kernel does not use libc
 * <stdint.h> or <stddef.h>).
 *
 * Target ABI is LP64: int is 32-bit; long, long long, and pointers are
 * 64-bit. Fixed-width types follow Linux's int-ll64.h convention so u64/s64
 * stay long long on both 32-bit and 64-bit architectures.
 */
#ifndef _MINUX_TYPES_H
#define _MINUX_TYPES_H

typedef unsigned char		u8;
typedef signed char		    s8;
typedef unsigned short		u16;
typedef signed short		s16;
typedef unsigned int		u32;
typedef signed int		    s32;
typedef unsigned long long	u64;
typedef signed long long	s64;

/* Pointer-sized integer types (long is 64-bit under LP64). */
typedef unsigned long		size_t;
typedef signed long		    ssize_t;
typedef unsigned long		uintptr_t;

typedef _Bool			    bool;
enum { false = 0, true = 1 };

#define NULL ((void *)0)

/* Fail at compile time if the target ABI violates type width assumptions. */
_Static_assert(sizeof(u8)  == 1, "u8 must be 1 byte");
_Static_assert(sizeof(u16) == 2, "u16 must be 2 bytes");
_Static_assert(sizeof(u32) == 4, "u32 must be 4 bytes");
_Static_assert(sizeof(u64) == 8, "u64 must be 8 bytes");
_Static_assert(sizeof(size_t) == sizeof(void *), "size_t must match pointer size");

#endif /* _MINUX_TYPES_H */
