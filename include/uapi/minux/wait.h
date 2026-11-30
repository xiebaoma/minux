#ifndef MINUX_UAPI_WAIT_H
#define MINUX_UAPI_WAIT_H

#define WNOHANG 1

#define WEXITSTATUS(status) (((status) >> 8) & 0xff)
#define WTERMSIG(status)    ((status) & 0x7f)
#define WIFEXITED(status)   (WTERMSIG(status) == 0)
#define WIFSIGNALED(status) (((signed char)(((status) & 0x7f) + 1) >> 1) > 0)

#endif
