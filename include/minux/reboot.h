#ifndef _MINUX_REBOOT_H
#define _MINUX_REBOOT_H

#include <minux/compiler.h>
#include <uapi/minux/reboot.h>

/* 在释放任务资源前确认平台可以关机，失败时仍能返回用户态。 */
int machine_prepare_power_off(void);
void machine_halt(void) __noreturn;
void machine_power_off(void) __noreturn;
void machine_restart(void) __noreturn;

#endif /* _MINUX_REBOOT_H */
