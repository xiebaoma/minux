#ifndef MINUX_X86_64_TIMER_H
#define MINUX_X86_64_TIMER_H

struct x86_acpi_platform;

/* Calibrate and arm the clock with local interrupts still disabled. */
const char *x86_timer_init(const struct x86_acpi_platform *platform);
void x86_timer_interrupt(void);

#endif
