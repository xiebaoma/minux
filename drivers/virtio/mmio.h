#ifndef _VIRTIO_MMIO_H
#define _VIRTIO_MMIO_H

#include <minux/types.h>

#define VIRTQ_MAX_SIZE 16U
#define VQ_NEXT 1
#define VQ_WRITE 2
#define VIRTIO_IRQ_USED 1U

struct virtq_desc {
    u64 address;     // 缓冲区的物理地址，供设备 DMA 访问
    u32 length;      // 缓冲区长度，单位是字节
    u16 flags;       // 使用方式
    u16 next;        // 下一个描述符在数组中的编号
};

_Static_assert(sizeof(struct virtq_desc) == 16, "split virtqueue descriptor layout");

struct virtq_used {
	u32 id, len;
};

/* 设备只读写本队列三个 DMA 区内的前 size 个槽。驱动负责串行访问。 */
struct virtqueue {
	u16 index, size;
	u16 last_used;
	struct virtq_desc desc[VIRTQ_MAX_SIZE] __attribute__((aligned(16)));
	struct {
		u16 flags;
		volatile u16 idx;
		u16 ring[VIRTQ_MAX_SIZE], used_event;
	} avail;
	struct {
		u16 flags;
		volatile u16 idx;
		struct virtq_used ring[VIRTQ_MAX_SIZE];
		u16 avail_event;
	} used;
};

struct virtio_mmio {
	uintptr_t regs;
	u64 timeout_ticks;
	u32 features;
	bool failed;
};

int virtio_mmio_match(uintptr_t regs, size_t size, u32 device_id);
int virtio_mmio_negotiate(struct virtio_mmio *v, u32 features_low);
int virtio_mmio_init_queue(struct virtio_mmio *v, struct virtqueue *q,
			   u16 index, u16 size, bool interrupts);
void virtio_mmio_ready(struct virtio_mmio *v);
int virtio_mmio_config64(struct virtio_mmio *v, unsigned int offset, u64 *result);
int virtio_mmio_config_bytes(struct virtio_mmio *v, unsigned int offset, u8 *buf, size_t size);
u32 virtio_mmio_ack_irq(struct virtio_mmio *v);
bool virtio_mmio_needs_reset(struct virtio_mmio *v);
int virtio_mmio_fail(struct virtio_mmio *v, int err);

bool virtq_set_desc(struct virtqueue *q, u16 id, const void *buf, u32 len, u16 flags, u16 next);
/* 发布一个描述符链。调用者须持有该链和一个空闲队列槽。 */
void virtq_add(struct virtqueue *q, u16 id);
void virtio_mmio_notify(struct virtio_mmio *v, const struct virtqueue *q);
/* 取出一项返回 1，未完成返回 0，设备给出的队列状态非法时返回负 errno。 */
int virtq_pop(struct virtqueue *q, struct virtq_used *used);

#endif
