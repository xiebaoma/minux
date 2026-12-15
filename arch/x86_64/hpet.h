#ifndef MINUX_X86_64_HPET_H
#define MINUX_X86_64_HPET_H

#include <stdint.h>

#define HPET_TIMER_CONFIG(timer) (0x100 + 0x20 * (timer))

static inline unsigned int x86_hpet_timer_count(uint64_t capabilities)
{
    return ((capabilities >> 8) & 0x1f) + 1;
}

#endif
