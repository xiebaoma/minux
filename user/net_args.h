#ifndef MINUX_USER_NET_ARGS_H
#define MINUX_USER_NET_ARGS_H

#include <arpa/inet.h>
#include <limits.h>

static inline int parse_positive(const char *text, unsigned int *out)
{
	unsigned int n = 0;

	for (; *text; text++) {
		unsigned int digit = (unsigned int)(*text - '0');
		if (digit > 9 || n > (UINT_MAX - digit) / 10)
			return -1;
		n = n * 10 + digit;
	}
	if (!n)
		return -1;
	*out = n;
	return 0;
}

static inline int parse_ipv4(const char *text, struct in_addr *addr)
{
	in_addr_t ip = 0;

	for (unsigned int i = 0; i < 4; i++) {
		unsigned int octet = 0, digits = 0;
		while (*text >= '0' && *text <= '9' && digits < 3) {
			octet = octet * 10 + (*text++ - '0');
			digits++;
		}
		if (!digits || octet > 255 || *text != (i < 3 ? '.' : '\0'))
			return -1;
		ip = (ip << 8) | octet;
		if (i < 3)
			text++;
	}
	addr->s_addr = htonl(ip);
	return 0;
}

#endif /* MINUX_USER_NET_ARGS_H */
