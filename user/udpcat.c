#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "net_args.h"

#define UDP_PAYLOAD_MAX 1472

static int fail(const char *operation)
{
	perror(operation);
	return 2;
}

static int send_packet(int fd, const struct sockaddr_in *address)
{
	unsigned char payload[UDP_PAYLOAD_MAX + 1];
	size_t size = 0;

	/* 多读一个字节，以区分恰好达到上限和超长输入。 */
	while (size < sizeof(payload)) {
		ssize_t n = read(STDIN_FILENO, payload + size, sizeof(payload) - size);

		if (n < 0)
			return fail("udpcat read");
		if (!n)
			break;
		size += n;
	}
	if (size > UDP_PAYLOAD_MAX) {
		fprintf(stderr, "udpcat: input exceeds %d bytes\n", UDP_PAYLOAD_MAX);
		return 2;
	}
	if (sendto(fd, payload, size, 0, (const struct sockaddr *)address, sizeof(*address)) < 0)
		return fail("udpcat sendto");
	return 0;
}

static int receive_packet(int fd, const struct sockaddr_in *address, unsigned int seconds)
{
	struct timespec timeout = { .tv_sec = seconds };
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	unsigned char payload[UDP_PAYLOAD_MAX];
	int ready;
	ssize_t size;

	if (bind(fd, (const struct sockaddr *)address, sizeof(*address)) < 0)
		return fail("udpcat bind");
	ready = ppoll(&pfd, 1, seconds ? &timeout : NULL, NULL);
	if (ready < 0)
		return fail("udpcat ppoll");
	if (!ready) {
		fprintf(stderr, "udpcat: receive timed out\n");
		return 1;
	}
	if (!(pfd.revents & POLLIN)) {
		errno = EIO;
		return fail("udpcat ppoll");
	}
	size = recvfrom(fd, payload, sizeof(payload), MSG_DONTWAIT | MSG_TRUNC, NULL, NULL);
	if (size < 0)
		return fail("udpcat recvfrom");
	if (size > (ssize_t)sizeof(payload)) {
		errno = EMSGSIZE;
		return fail("udpcat recvfrom");
	}
	if (write_all(STDOUT_FILENO, payload, size) < 0)
		return fail("udpcat write");
	return 0;
}

int main(int argc, char *argv[])
{
	struct sockaddr_in address = { .sin_family = AF_INET };
	unsigned int port, seconds = 0;
	int listen = 0;
	int arg = 1, fd, result;

	while (arg < argc && argv[arg][0] == '-') {
		const char *option = argv[arg++];

		if (!strcmp(option, "--"))
			break;
		if (!strcmp(option, "-l")) {
			listen = 1;
		} else if (!strcmp(option, "-W")) {
			if (arg == argc || parse_positive(argv[arg++], &seconds) < 0)
				goto usage;
		} else {
			goto usage;
		}
	}
	if (argc - arg != 2 || (seconds && !listen) ||
	    parse_ipv4(argv[arg], &address.sin_addr) < 0 ||
	    parse_positive(argv[arg + 1], &port) < 0 || port > 65535)
		goto usage;

	address.sin_port = htons((in_port_t)port);
	fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (fd < 0)
		return fail("udpcat socket");
	result = listen ? receive_packet(fd, &address, seconds) : send_packet(fd, &address);
	close(fd);
	return result;

usage:
	fprintf(stderr, "usage: udpcat IPv4 port\n"
			"       udpcat -l [-W seconds] IPv4 port\n");
	return 2;
}
