#include <minux/block.h>
#include <minux/container_of.h>
#include <minux/errno.h>
#include <minux/io.h>
#include <minux/string.h>
#include <minux/virtio_blk.h>
#include "mmio.h"

#define VIRTIO_BLK_SLOTS 3

enum {
	VIRTIO_BLK_T_IN  = 0,
	VIRTIO_BLK_T_OUT = 1,
	VIRTIO_BLK_F_RO  = 1U << 5,
};

struct virtio_blk {
	struct block_device dev;
	struct virtio_mmio transport;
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
	if (d->transport.failed)
		return -EIO;
	d->header.type = cpu_to_le32(type);
	d->header.reserved = 0;
	d->header.sector = cpu_to_le64(sector);
	d->status = 0xff;
	d->transport.desc[1].flags = cpu_to_le16(data_flags);
	return virtio_mmio_submit(&d->transport, written);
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

static bool set_desc(struct virtio_blk *d, unsigned int index, const void *buf,
		     u32 size, u16 flags)
{
	u64 address;

	if (!dma_address(buf, &address))
		return false;
	d->transport.desc[index] = (struct virtq_desc){
		.address = cpu_to_le64(address), .length = cpu_to_le32(size),
		.flags = cpu_to_le16(flags), .next = cpu_to_le16(index + 1),
	};
	return true;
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
	if (!set_desc(d, 0, &d->header, sizeof(d->header), VQ_NEXT) ||
	    !set_desc(d, 1, d->data, sizeof(d->data), VQ_NEXT | VQ_WRITE) ||
	    !set_desc(d, 2, &d->status, 1, VQ_WRITE))
		return -EIO;
	err = virtio_mmio_start(&d->transport, VIRTIO_BLK_F_RO);
	if (err)
		return err;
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
