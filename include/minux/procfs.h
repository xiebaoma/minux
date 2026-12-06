#ifndef _MINUX_PROCFS_H
#define _MINUX_PROCFS_H

struct path;

int procfs_mount(const struct path *root);
void procfs_forget_pid(int pid);

#endif
