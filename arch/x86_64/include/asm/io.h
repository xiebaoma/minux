#ifndef _ASM_X86_64_IO_H
#define _ASM_X86_64_IO_H

/* Order accesses to UC registers and coherent DMA memory. */
static inline void io_barrier(void)
{
	__asm__ volatile("mfence" ::: "memory");
}

#endif
