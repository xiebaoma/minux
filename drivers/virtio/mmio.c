#include <minux/errno.h>
#include <minux/io.h>
#include "mmio.h"

enum {
	MAGIC = 0x00, VERSION = 0x04, DEVICE_ID = 0x08,
	DEVICE_FEATURES = 0x10, DEVICE_FEATURES_SEL = 0x14,
	DRIVER_FEATURES = 0x20, DRIVER_FEATURES_SEL = 0x24,
	QUEUE_SEL = 0x30, QUEUE_NUM_MAX = 0x34, QUEUE_NUM = 0x38, QUEUE_READY = 0x44,
	QUEUE_NOTIFY = 0x50, INTERRUPT_STATUS = 0x60, INTERRUPT_ACK = 0x64, STATUS = 0x70,
	QUEUE_DESC = 0x80, QUEUE_AVAIL = 0x90, QUEUE_USED = 0xa0,
	CONFIG_GENERATION = 0xfc, CONFIG = 0x100,
};

enum { ACK = 1, DRIVER = 2, DRIVER_OK = 4, FEATURES_OK = 8, NEEDS_RESET = 64, FAILED = 128 };

//检查某段 MMIO 地址是不是指定类型、且版本受支持的 virtio 设备。它只做识别，还没有初始化设备。
int virtio_mmio_match(uintptr_t regs, size_t size, u32 device_id)
{
	if (size < CONFIG + 8 || (regs & 3))
		return -EINVAL;
	if (mmio_read32(regs + MAGIC) != 0x74726976 || mmio_read32(regs + DEVICE_ID) != device_id)
		return -ENODEV;
	return mmio_read32(regs + VERSION) == 2 ? 0 : -ENOTSUP;
}

int virtio_mmio_fail(struct virtio_mmio *v, int err)
{
	/* 未完成的 DMA 可能仍到达。停止复用队列并保留其静态缓冲区。 */
	v->failed = true;
	mmio_write32(v->regs + STATUS, mmio_read32(v->regs + STATUS) | FAILED);
	return err;
}

static bool set_queue_address(uintptr_t reg, const void *ptr)
{
	u64 address;

	if (!dma_address(ptr, &address))
		return false;
	mmio_write32(reg, (u32)address);
	mmio_write32(reg + 4, (u32)(address >> 32));
	return true;
}

int virtio_mmio_negotiate(struct virtio_mmio *v, u32 features_low)
{
	uintptr_t r = v->regs;
	u64 start = io_clock_ticks();

	mmio_write32(r + STATUS, 0);
	while (mmio_read32(r + STATUS))
		if (io_clock_ticks() - start >= v->timeout_ticks)
			return virtio_mmio_fail(v, -ETIMEDOUT);
	mmio_write32(r + STATUS, ACK);
	mmio_write32(r + STATUS, ACK | DRIVER);
	mmio_write32(r + DEVICE_FEATURES_SEL, 1);
	if (!(mmio_read32(r + DEVICE_FEATURES) & 1)) /* VIRTIO_F_VERSION_1, bit 32 */
		return virtio_mmio_fail(v, -ENOTSUP);
	mmio_write32(r + DRIVER_FEATURES_SEL, 1);
	mmio_write32(r + DRIVER_FEATURES, 1);
	mmio_write32(r + DEVICE_FEATURES_SEL, 0);
	mmio_write32(r + DRIVER_FEATURES_SEL, 0);
	v->features = mmio_read32(r + DEVICE_FEATURES) & features_low;
	mmio_write32(r + DRIVER_FEATURES, v->features);
	mmio_write32(r + STATUS, ACK | DRIVER | FEATURES_OK);
	if (!(mmio_read32(r + STATUS) & FEATURES_OK))
		return virtio_mmio_fail(v, -ENOTSUP);
	return 0;
}

int virtio_mmio_init_queue(struct virtio_mmio *v, struct virtqueue *q,
			   u16 index, u16 size, bool interrupts)
{
	uintptr_t r = v->regs;

	if (!size || size > VIRTQ_MAX_SIZE || (size & (size - 1)))
		return virtio_mmio_fail(v, -EINVAL);
	mmio_write32(r + QUEUE_SEL, index);
	if (mmio_read32(r + QUEUE_READY) || mmio_read32(r + QUEUE_NUM_MAX) < size)
		return virtio_mmio_fail(v, -ENOTSUP);
	q->index = index;
	q->size = size;
	q->avail.flags = cpu_to_le16(interrupts ? 0 : 1); /* NO_INTERRUPT */
	mmio_write32(r + QUEUE_NUM, size);
	if (!set_queue_address(r + QUEUE_DESC, q->desc) ||
	    !set_queue_address(r + QUEUE_AVAIL, &q->avail) ||
	    !set_queue_address(r + QUEUE_USED, &q->used))
		return virtio_mmio_fail(v, -EIO);
	mmio_write32(r + QUEUE_READY, 1);
	return 0;
}

//写的是 virtio-mmio 的 STATUS 寄存器（偏移 0x70） ，作用是给设备发“初始化完成、可以开跑”的信号
void virtio_mmio_ready(struct virtio_mmio *v)
{
	mmio_write32(v->regs + STATUS, ACK | DRIVER | FEATURES_OK | DRIVER_OK);
}

int virtio_mmio_config64(struct virtio_mmio *v, unsigned int offset, u64 *result)
{
	uintptr_t r = v->regs;
	u64 start = io_clock_ticks();

	do {
		u32 gen = mmio_read32(r + CONFIG_GENERATION);
		u32 low = mmio_read32(r + CONFIG + offset);
		u32 high = mmio_read32(r + CONFIG + offset + 4);
		if (gen == mmio_read32(r + CONFIG_GENERATION)) {
			*result = (u64)high << 32 | low;
			return 0;
		}
	} while (io_clock_ticks() - start < v->timeout_ticks);
	return virtio_mmio_fail(v, -ETIMEDOUT);
}

int virtio_mmio_config_bytes(struct virtio_mmio *v, unsigned int offset, u8 *buf, size_t size)
{
	uintptr_t r = v->regs;
	u64 start = io_clock_ticks();
	const volatile u8 *config = (const volatile u8 *)(r + CONFIG + offset);

	do {
		u32 gen = mmio_read32(r + CONFIG_GENERATION);

		for (size_t i = 0; i < size; i++)
			buf[i] = config[i];
		io_barrier();
		if (gen == mmio_read32(r + CONFIG_GENERATION))
			return 0;
	} while (io_clock_ticks() - start < v->timeout_ticks);
	return virtio_mmio_fail(v, -ETIMEDOUT);
}

u32 virtio_mmio_ack_irq(struct virtio_mmio *v)
{
	u32 pending = mmio_read32(v->regs + INTERRUPT_STATUS);

	if (pending)
		mmio_write32(v->regs + INTERRUPT_ACK, pending);
	return pending;
}

bool virtio_mmio_needs_reset(struct virtio_mmio *v)
{
	return mmio_read32(v->regs + STATUS) & NEEDS_RESET;
}

bool virtq_set_desc(struct virtqueue *q, u16 id, const void *buf, u32 len, u16 flags, u16 next)
{
	u64 address;

	if (!dma_address(buf, &address))
		return false;
	q->desc[id] = (struct virtq_desc){
		.address = cpu_to_le64(address), .length = cpu_to_le32(len),
		.flags = cpu_to_le16(flags), .next = cpu_to_le16(next),
	};
	return true;
}

void virtq_add(struct virtqueue *q, u16 id)
{
	u16 idx = le16_to_cpu(q->avail.idx);

	q->avail.ring[idx % q->size] = cpu_to_le16(id);
	io_barrier();
	q->avail.idx = cpu_to_le16(idx + 1);
}

void virtio_mmio_notify(struct virtio_mmio *v, const struct virtqueue *q)
{
	mmio_write32(v->regs + QUEUE_NOTIFY, q->index);
}

int virtq_pop(struct virtqueue *q, struct virtq_used *used)
{
	u16 pending = le16_to_cpu(q->used.idx) - q->last_used;
	u16 inflight;
	unsigned int slot;

	if (!pending)
		return 0;
	inflight = le16_to_cpu(q->avail.idx) - q->last_used;
	if (pending > inflight || inflight > q->size)
		return -EIO;
	/* 观察到 used.idx 之后，才读取完成项和设备写入的内容。 */
	io_barrier();
	slot = q->last_used % q->size;
	used->id = le32_to_cpu(q->used.ring[slot].id);
	used->len = le32_to_cpu(q->used.ring[slot].len);
	if (used->id >= q->size)
		return -EIO;
	q->last_used++;
	return 1;
}
