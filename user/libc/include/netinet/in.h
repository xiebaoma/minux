#ifndef MINUX_USER_NETINET_IN_H
#define MINUX_USER_NETINET_IN_H

#include <stdint.h>
#include <sys/socket.h>

typedef uint16_t in_port_t;
typedef uint32_t in_addr_t;

#define INADDR_ANY 0U
#define INADDR_LOOPBACK 0x7f000001U

struct in_addr {
	in_addr_t s_addr;
};

struct sockaddr_in {
	sa_family_t sin_family;
	in_port_t sin_port;
	struct in_addr sin_addr;
	unsigned char sin_zero[8];
};

static inline uint16_t htons(uint16_t value)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	return (uint16_t)((value << 8) | (value >> 8));
#else
	return value;
#endif
}

static inline uint32_t htonl(uint32_t value)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	/* freestanding RV64IMAC 使用移位实现动态字节交换。 */
	return (value << 24) | ((value & 0x0000ff00U) << 8) |
	       ((value >> 8) & 0x0000ff00U) | (value >> 24);
#else
	return value;
#endif
}

static inline uint16_t ntohs(uint16_t value)
{
	return htons(value);
}

static inline uint32_t ntohl(uint32_t value)
{
	return htonl(value);
}

#endif /* MINUX_USER_NETINET_IN_H */
