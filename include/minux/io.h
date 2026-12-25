#ifndef _MINUX_IO_H
#define _MINUX_IO_H

#include <minux/byteorder.h>
#include <asm/io.h>

static inline u8 mmio_read8(uintptr_t addr)
{
	u8 value = *(volatile u8 *)addr;
	io_barrier();
	return value;
}

static inline void mmio_write8(uintptr_t addr, u8 value)
{
	io_barrier();
	*(volatile u8 *)addr = value;
	io_barrier();
}

static inline u16 mmio_read16(uintptr_t addr)
{
	u16 value = *(volatile u16 *)addr;
	io_barrier();
	return le16_to_cpu(value);
}

static inline void mmio_write16(uintptr_t addr, u16 value)
{
	io_barrier();
	*(volatile u16 *)addr = cpu_to_le16(value);
	io_barrier();
}

static inline u32 mmio_read32(uintptr_t addr)
{
	u32 value = *(volatile u32 *)addr;
	io_barrier();
	return le32_to_cpu(value);
}

static inline void mmio_write32(uintptr_t addr, u32 value)
{
	io_barrier();
	*(volatile u32 *)addr = cpu_to_le32(value);
	io_barrier();
}

#endif
