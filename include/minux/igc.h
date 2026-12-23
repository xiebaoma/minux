#ifndef _MINUX_IGC_H
#define _MINUX_IGC_H

#include <minux/types.h>

/* Discover I226-V identities and link status before enabling any DMA queues. */
void igc_probe_boot(void);
/* After the monotonic clock starts, prepare the selected controller for direct DMA. */
void igc_init_boot(bool direct_dma);

#endif
