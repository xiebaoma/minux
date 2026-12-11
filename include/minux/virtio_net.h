#ifndef _MINUX_VIRTIO_NET_H
#define _MINUX_VIRTIO_NET_H

#include <minux/types.h>

struct net_device;

/* 当前平台只挂载一张使用现代 MMIO 接口的 virtio 网卡。 */
int virtio_net_probe(uintptr_t regs, size_t size, u32 clock_hz, struct net_device **out);
void virtio_net_handle_interrupt(void);

#ifdef CONFIG_SELFTEST
bool virtio_net_tx_idle(void);
#endif

#endif /* _MINUX_VIRTIO_NET_H */
