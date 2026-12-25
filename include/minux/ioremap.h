#ifndef _MINUX_IOREMAP_H
#define _MINUX_IOREMAP_H

#include <minux/types.h>

/*
 * Map physical MMIO range [@phys, @phys + @size) into the shared high-half
 * kernel I/O window with device memory attributes, preserving the caller's
 * page offset in the returned pointer. Each call creates an independent
 * virtual mapping; returns NULL if the range is invalid, disallowed, or
 * cannot be mapped.
 */
volatile void *ioremap(u64 phys, size_t size);

/*
 * Unmap a mapping previously created by ioremap() (or architecture firmware
 * wrappers backed by ioremap_range()). @addr must be the exact pointer
 * returned by the mapping call; NULL and unknown pointers are ignored.
 */
void iounmap(const volatile void *addr);

#endif /* _MINUX_IOREMAP_H */
