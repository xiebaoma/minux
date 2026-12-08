#ifndef MINUX_UAPI_SOCKET_H
#define MINUX_UAPI_SOCKET_H

#define AF_INET 2
#define SOCK_STREAM 1
#define SOCK_DGRAM 2
#define SOCK_NONBLOCK 04000

#define IPPROTO_ICMP 1
#define IPPROTO_UDP 17

#define MSG_TRUNC 0x20
#define MSG_DONTWAIT 0x40

/* RV64 sockaddr_in 的布局。端口和地址使用网络字节序。 */
struct minux_sockaddr_in {
	unsigned short family;
	unsigned short port;
	unsigned int addr;
	unsigned char zero[8];
};

#endif /* MINUX_UAPI_SOCKET_H */
