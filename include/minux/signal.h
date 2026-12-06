#ifndef _MINUX_SIGNAL_H
#define _MINUX_SIGNAL_H

#include <uapi/minux/signal.h>

#ifndef __ASSEMBLER__
#include <minux/types.h>

struct task_struct;

bool signal_has_pending(const struct task_struct *task);
int signal_send_pid(int pid, int sig);
int signal_send_pgid(int pgid, int sig);
/* 在同一关中断区间内设置临时掩码并检查等待条件。 */
void signal_set_wait_mask(minux_sigset_t mask);
void signal_restore_wait_mask(void);
void signal_deliver_pending(void);
#endif

#endif /* _MINUX_SIGNAL_H */
