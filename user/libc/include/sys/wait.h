#ifndef MINUX_USER_SYS_WAIT_H
#define MINUX_USER_SYS_WAIT_H

#include <minux/wait.h>
#include <sys/types.h>

struct rusage;

pid_t wait(int *status);
pid_t waitpid(pid_t pid, int *status, int options);
pid_t wait4(pid_t pid, int *status, int options, struct rusage *rusage);

#endif
