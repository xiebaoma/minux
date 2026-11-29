#ifndef _MINUX_SIGNAL_H
#define _MINUX_SIGNAL_H

#include <uapi/minux/signal.h>

#ifndef __ASSEMBLER__
#include <minux/types.h>

struct task_struct;

bool signal_has_pending(const struct task_struct *task);
int signal_send_pid(int pid, int sig);
int signal_send_pgid(int pgid, int sig);
void signal_deliver_pending(void);
#endif

#endif /* _MINUX_SIGNAL_H */
