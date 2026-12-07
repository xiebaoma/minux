#include <minux/block.h>
#include <minux/container_of.h>
#include <minux/errno.h>
#include <minux/io.h>
#include <minux/string.h>
#include <minux/virtio_blk.h>
#include "mmio.h"

#define VIRTIO_BLK_SLOTS 3
#define VIRTIO_BLK_QUEUE_SIZE 4

enum {
	VIRTIO_BLK_T_IN  = 0,
	VIRTIO_BLK_T_OUT = 1,
	VIRTIO_BLK_F_RO  = 1U << 5,
};

struct virtio_blk {
	struct block_device dev;
	struct virtio_mmio transport;
	struct virtqueue queue;
	struct {
		u32 type, reserved;
		u64 sector;
	} header;
	u8 data[BLK_SECTOR_SIZE];
	u8 status;
};

/* 设备实例和 DMA 区常驻内核数据段，生命周期覆盖整个设备运行期。 */
static struct virtio_blk disks[VIRTIO_BLK_SLOTS];
_Static_assert(sizeof(disks[0].header) == 16, "virtio-blk request header layout");

static int submit_sector(struct virtio_blk *d, u32 type, u64 sector,
			 u16 data_flags, u32 *written)
{
	struct virtq_used used;
	u64 start;
	int ret;

	if (d->transport.failed)
		return -EIO;
	d->header.type = cpu_to_le32(type);
	d->header.reserved = 0;
	d->header.sector = cpu_to_le64(sector);
	d->status = 0xff;
	d->queue.desc[1].flags = cpu_to_le16(data_flags);
	/* 块设备仍一次只提交一个请求，由调用线程轮询完成。 */
	start = io_clock_ticks();
	virtq_add(&d->queue, 0);
	virtio_mmio_notify(&d->transport, &d->queue);
	while ((ret = virtq_pop(&d->queue, &used)) == 0)
		if (io_clock_ticks() - start >= d->transport.timeout_ticks)
			return virtio_mmio_fail(&d->transport, -ETIMEDOUT);
	if (ret < 0 || used.id != 0 || virtio_mmio_needs_reset(&d->transport))
		return virtio_mmio_fail(&d->transport, -EIO);
	*written = used.len;
	virtio_mmio_ack_irq(&d->transport);
	return 0;
}

static int read_sector(struct block_device *dev, u64 sector, void *dst)
{
	struct virtio_blk *d = container_of(dev, struct virtio_blk, dev);
	u32 written;
	int err = submit_sector(d, VIRTIO_BLK_T_IN, sector,
				VQ_NEXT | VQ_WRITE, &written);

	if (err)
		return err;
	if (written > sizeof(d->data) + 1 || !written)
		return virtio_mmio_fail(&d->transport, -EIO);
	if (d->status != 0)
		return -EIO;
	if (written != sizeof(d->data) + 1)
		return virtio_mmio_fail(&d->transport, -EIO);
	memcpy(dst, d->data, sizeof(d->data));
	return 0;
}

static int write_sector(struct block_device *dev, u64 sector, const void *src)
{
	struct virtio_blk *d = container_of(dev, struct virtio_blk, dev);
	u32 written;
	int err;

	if (dev->read_only)
		return -EROFS;
	memcpy(d->data, src, sizeof(d->data));
	err = submit_sector(d, VIRTIO_BLK_T_OUT, sector, VQ_NEXT, &written);
	if (err)
		return err;
	if (written != 1)
		return virtio_mmio_fail(&d->transport, -EIO);
	if (d->status != 0)
		return -EIO;
	return 0;
}

int virtio_blk_probe(uintptr_t regs, size_t size, u32 clock_hz, struct block_device **out)
{
	struct virtio_blk *d = NULL;
	int err;

	if (!out)
		return -EINVAL;
	err = virtio_mmio_match(regs, size, 2);
	if (err)
		return err;
	for (size_t i = 0; i < VIRTIO_BLK_SLOTS; i++) {
		if (disks[i].transport.regs == regs) {
			/* 同一队列只初始化一次，失败的 DMA 区也不能再复用。 */
			if (!disks[i].dev.read_sector || disks[i].transport.failed)
				return -EIO;
			*out = &disks[i].dev;
			return 0;
		}
		if (!d && !disks[i].transport.regs)
			d = &disks[i];
	}
	if (!d)
		return -EBUSY;

	d->transport.regs = regs;
	d->transport.timeout_ticks = 2ULL * clock_hz;
	if (!virtq_set_desc(&d->queue, 0, &d->header, sizeof(d->header), VQ_NEXT, 1) ||
	    !virtq_set_desc(&d->queue, 1, d->data, sizeof(d->data), VQ_NEXT | VQ_WRITE, 2) ||
	    !virtq_set_desc(&d->queue, 2, &d->status, 1, VQ_WRITE, 0))
		return -EIO;
	err = virtio_mmio_negotiate(&d->transport, VIRTIO_BLK_F_RO);
	if (err)
		return err;
	err = virtio_mmio_init_queue(&d->transport, &d->queue, 0, VIRTIO_BLK_QUEUE_SIZE, false);
	if (err)
		return err;
	virtio_mmio_ready(&d->transport);
	err = virtio_mmio_config64(&d->transport, 0, &d->dev.sectors);
	if (err)
		return err;
	d->dev.read_only = (d->transport.features & VIRTIO_BLK_F_RO) != 0;
	d->dev.read_sector = read_sector;
	if (!d->dev.read_only)
		d->dev.write_sector = write_sector;
	*out = &d->dev;
	return 0;
}
