/*
 * 停机与关机。对照 Linux 的 arch/riscv/kernel/reset.c。
 */
#include <minux/irq.h>
#include <minux/reboot.h>
#include <asm/sbi.h>

void machine_halt(void)
{
	arch_local_irq_save();
	for (;;)
		asm volatile("wfi");
}

void machine_power_off(void)
{
	sbi_shutdown();
}

void machine_restart(void)
{
	sbi_reboot();
}
