#ifndef _MINUX_SLAB_H
#define _MINUX_SLAB_H

#include <minux/types.h>

/* Initialize kernel slab caches once during boot, after buddy_init(). */
void slab_init(void);

/*
 * Allocate @size bytes of kernel memory (never exposed directly to user space).
 * Safe in both normal kernel and interrupt context; never sleeps. Returns an
 * uninitialized buffer aligned to at least 16 bytes, or NULL if @size is 0,
 * exceeds the maximum buddy block size, or memory is exhausted.
 */
void *kmalloc(size_t size);

/* Allocate @size bytes like kmalloc() and zero-fill the requested @size bytes. */
void *kzalloc(size_t size);

/*
 * Free a pointer previously returned by kmalloc() or kzalloc(). NULL,
 * invalid/interior pointers, double frees, and pages owned directly by buddy
 * callers are safely ignored.
 */
void kfree(const void *ptr);

/* Return the number of currently allocated small slab objects. */
size_t slab_allocated_objects(void);

#endif /* _MINUX_SLAB_H */
