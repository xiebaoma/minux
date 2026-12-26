#ifndef MINUX_X86_64_TIMER_H
#define MINUX_X86_64_TIMER_H

#include <minux/types.h>

struct x86_acpi_platform;

/* Prepare the discovered platform clock, leaving the LAPIC timer masked. */
void x86_platform_prepare_timer(void);
/* Calibrate the clock with local interrupts disabled and leave the LAPIC timer masked. */
const char *x86_timer_init(const struct x86_acpi_platform *platform);
/* Arm the first tick after the scheduler is ready, with local interrupts disabled. */
void x86_timer_start(void);
void x86_timer_interrupt(bool user_tick);
void x86_lapic_eoi(void);

#endif
