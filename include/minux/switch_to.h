#ifndef _MINUX_SWITCH_TO_H
#define _MINUX_SWITCH_TO_H

#include <minux/compiler.h>
#include <minux/types.h>

struct arch_thread_context;
struct pt_regs;

/* 架构在新栈上建立初始现场，首次切入时调用 start。 */
struct arch_thread_context *arch_init_thread(void *stack_top, void (*start)(void));
void arch_setup_user_regs(struct pt_regs *regs, uintptr_t user_pc, uintptr_t user_sp);
/* 同时在内核栈上准备首次进入用户态的寄存器现场。 */
struct arch_thread_context *arch_init_user_thread(void *stack_top, void (*start)(void),
						 uintptr_t user_pc, uintptr_t user_sp);
struct arch_thread_context *arch_init_fork_thread(void *stack_top, void (*start)(void),
						 const struct pt_regs *parent);
/* 关本地中断时，从新任务的初始现场进入用户态。 */
void arch_enter_user(void *stack_top) __noreturn;
/* user_stack_top 是下一任务从用户态进入内核时使用的栈顶，内核任务传 NULL。 */
void arch_switch_to(struct arch_thread_context **prev,
			    struct arch_thread_context *next, void *user_stack_top);

#endif /* _MINUX_SWITCH_TO_H */
