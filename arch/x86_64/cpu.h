#ifndef MINUX_X86_64_CPU_H
#define MINUX_X86_64_CPU_H

#include <stdint.h>

static inline uint32_t x86_cpuid(uint32_t leaf, uint32_t *edx)
{
    uint32_t eax, ebx, ecx;

    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(*edx)
                     : "a"(leaf), "c"(0));
    return eax;
}

static inline uint64_t x86_read_msr(uint32_t msr)
{
    uint32_t low, high;

    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return (uint64_t)high << 32 | low;
}

static inline void x86_outb(uint16_t port, uint8_t value)
{
    __asm__ volatile("outb %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint8_t x86_inb(uint16_t port)
{
    uint8_t value;

    __asm__ volatile("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

#endif
