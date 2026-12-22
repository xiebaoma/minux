#ifndef _MINUX_IOREMAP_H
#define _MINUX_IOREMAP_H

#include <minux/types.h>

/* Map device registers uncached. Each successful call owns a separate mapping. */
volatile void *ioremap(u64 phys, size_t size);
/* Release the exact pointer returned by the mapping call. NULL is allowed. */
void iounmap(const volatile void *addr);

#endif
