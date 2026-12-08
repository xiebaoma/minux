#ifndef MINUX_USER_SYS_SOCKET_H
#define MINUX_USER_SYS_SOCKET_H

#include <stddef.h>
#include <sys/types.h>
#include <minux/socket.h>

typedef unsigned short sa_family_t;
typedef unsigned int socklen_t;

struct sockaddr {
	sa_family_t sa_family;
	char sa_data[14];
};

int socket(int domain, int type, int protocol);
int bind(int fd, const struct sockaddr *addr, socklen_t addrlen);
ssize_t sendto(int fd, const void *buf, size_t len, int flags,
	       const struct sockaddr *dest, socklen_t addrlen);
ssize_t recvfrom(int fd, void *buf, size_t len, int flags,
		 struct sockaddr *src, socklen_t *addrlen);

#endif /* MINUX_USER_SYS_SOCKET_H */
