#ifndef _MINUX_IGC_H
#define _MINUX_IGC_H

#include <minux/types.h>

#define IGC_RING_COUNT 64U
#define IGC_MAX_FRAME_LEN 1514U

struct igc_stats {
	u64 tx_submitted, tx_completed, tx_full, tx_aborted;
	u64 rx_received, rx_dropped, rx_recycled;
	u64 resets;
};

/* Discover I226-V identities and link status before enabling any DMA queues. */
void igc_probe_boot(void);
/* After the monotonic clock starts, initialize the selected controller and its queues. */
void igc_init_boot(bool direct_dma);
/* Quiesce any initialized I226-V controller and disable PCIe DMA before poweroff or reboot. */
void igc_shutdown(void);

/* Register the initialized controller as eth0 before net_start(). */
void igc_net_register(void);
/* Log final eth0 counters before igc_shutdown() disables the controller. */
void igc_net_shutdown(void);
/* After registration, a single poller queues one frame (1), finds none (0), or returns -errno. */
int igc_net_poll_rx(void);

/* Copy the selected controller's MAC address. */
int igc_get_mac(u8 mac[6]);
/* Return 1 for link up, 0 for link down, or a negative error. */
int igc_link_status(void);
/* Submit a frame without FCS. Short frames are zero-padded. Returns 0 when queued,
 * -EAGAIN when no slot is available, or -ENETDOWN if the link is down.
 */
int igc_tx_submit(const void *frame, size_t len);
/* Poll from ordinary kernel context even when idle. Returns the number of TX
 * completions observed. A stalled DMA queue may be reset during this call.
 */
int igc_poll_tx(void);
/* Copy one complete frame without FCS. Returns its length, 0 if none is
 * available, or a negative error. A frame that exceeds capacity is discarded.
 */
ssize_t igc_poll_rx(void *frame, size_t capacity);
/* Snapshot software counters. tx_aborted counts unconfirmed TX on reset/failure.
 * rx_recycled counts receive descriptors returned to the running queue.
 */
int igc_get_stats(struct igc_stats *stats);

/* Read back the active MAC, PCI and queue configuration against driver state. */
bool igc_check_ready(void);
/* Print register, software cursor, counter and raw descriptor diagnostics. */
void igc_dump_state(void);

#endif
