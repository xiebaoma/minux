#ifndef _MINUX_IRQ_H
#define _MINUX_IRQ_H

/* 保存并关闭本地总中断开关，随后用返回值恢复。 */
unsigned long arch_local_irq_save(void);
void arch_local_irq_restore(unsigned long flags);
void arch_local_irq_enable(void);

/* 关中断时进入 idle 等待，返回时仍关中断，由调用者恢复原状态。 */
void arch_wait_for_interrupt(void);

#endif /* _MINUX_IRQ_H */
