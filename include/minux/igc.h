#ifndef _MINUX_IGC_H
#define _MINUX_IGC_H

#include <minux/types.h>

typedef volatile void *(*igc_map_mmio_fn)(const void *context, u64 phys, u64 size);

/* Discover I226-V identities and link status before enabling any DMA queues. */
void igc_probe_boot(igc_map_mmio_fn map_mmio, const void *context);

#endif
