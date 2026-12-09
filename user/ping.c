#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <minux/icmp.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define NSEC_PER_SEC 1000000000ULL

struct echo_packet {
	struct minux_icmp_echo header;
	unsigned char payload[8];
};

_Static_assert(sizeof(struct minux_icmp_echo) == ICMP_HEADER_LEN, "ICMP Echo header size");
_Static_assert(sizeof(struct echo_packet) == ICMP_HEADER_LEN + 8, "ping packet size");

static int parse_positive(const char *text, unsigned int *out)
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

static int parse_ipv4(const char *text, struct in_addr *addr)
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

static int monotonic_ns(unsigned long long *ns)
{
	struct timespec now;

	if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
		return -1;
	*ns = (unsigned long long)now.tv_sec * NSEC_PER_SEC + now.tv_nsec;
	return 0;
}

static struct timespec as_timespec(unsigned long long ns)
{
	return (struct timespec){ .tv_sec = ns / NSEC_PER_SEC, .tv_nsec = ns % NSEC_PER_SEC };
}

static int wait_reply(int fd, const struct sockaddr_in *target, const struct echo_packet *request,
		      unsigned long long start, unsigned long long timeout, unsigned long long *rtt)
{
	for (;;) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		struct sockaddr_in peer;
		socklen_t peer_len = sizeof(peer);
		struct echo_packet reply;
		unsigned long long now;
		ssize_t n;

		if (monotonic_ns(&now) < 0)
			return -1;
		if (now - start >= timeout)
			return 0;
		struct timespec left = as_timespec(timeout - (now - start));
		int ready = ppoll(&pfd, 1, &left, NULL);
		if (ready <= 0) {
			if (ready < 0 && errno == EINTR)
				continue;
			return ready;
		}
		if (!(pfd.revents & POLLIN)) {
			errno = EIO;
			return -1;
		}
		n = recvfrom(fd, &reply, sizeof(reply), MSG_DONTWAIT | MSG_TRUNC,
			     (struct sockaddr *)&peer, &peer_len);
		if (n < 0) {
			if (errno == EAGAIN || errno == EINTR)
				continue;
			return -1;
		}
		if (n != sizeof(reply) || peer_len != sizeof(peer) || peer.sin_family != AF_INET ||
		    peer.sin_addr.s_addr != target->sin_addr.s_addr || reply.header.type != ICMP_ECHOREPLY ||
		    reply.header.code || reply.header.seq != request->header.seq ||
		    memcmp(reply.payload, request->payload, sizeof(reply.payload)))
			continue;
		if (monotonic_ns(&now) < 0)
			return -1;
		*rtt = now - start;
		return *rtt < timeout;
	}
}

static int ping(int fd, const char *name, const struct sockaddr_in *target,
		unsigned int count, unsigned int timeout)
{
	unsigned long long sent = 0, received = 0;

	printf("PING %s\n", name);
	fflush(stdout);
	while (!count || sent < count) {
		struct echo_packet request = { .header = { .type = ICMP_ECHO, .seq = htons((uint16_t)(sent + 1)) } };
		unsigned long long start, now, rtt;
		int result;

		if (monotonic_ns(&start) < 0)
			goto fail;
		memcpy(request.payload, &start, sizeof(request.payload));
		if (sendto(fd, &request, sizeof(request), 0, (const struct sockaddr *)target, sizeof(*target)) < 0)
			goto fail;
		sent++;
		result = wait_reply(fd, target, &request, start, timeout * NSEC_PER_SEC, &rtt);
		if (result < 0)
			goto fail;
		if (result) {
			received++;
			printf("%lu bytes from %s: icmp_seq=%u time=%llu.%03llu ms\n", (unsigned long)sizeof(request),
			       name, (unsigned int)ntohs(request.header.seq), rtt / 1000000, rtt / 1000 % 1000);
		} else {
			printf("Request timeout for icmp_seq=%u\n", (unsigned int)ntohs(request.header.seq));
		}
		fflush(stdout);
		if (count && sent == count)
			break;
		if (monotonic_ns(&now) < 0)
			goto fail;
		if (now - start < NSEC_PER_SEC) {
			struct timespec pause = as_timespec(NSEC_PER_SEC - (now - start));
			if (nanosleep(&pause, NULL) < 0)
				goto fail;
		}
	}
	printf("%llu packets transmitted, %llu received\n", sent, received);
	return received == sent ? 0 : 1;

fail:
	perror("ping");
	return 2;
}

int main(int argc, char *argv[])
{
	struct sockaddr_in target = { .sin_family = AF_INET };
	unsigned int count = 0, timeout = 1;
	int i = 1, fd, result;

	while (i < argc && argv[i][0] == '-') {
		const char *arg = argv[i++], *value;
		unsigned int *option;

		if (!strcmp(arg, "--"))
			break;
		if (arg[1] == 'c')
			option = &count;
		else if (arg[1] == 'W')
			option = &timeout;
		else
			goto usage;
		value = arg[2] ? arg + 2 : argv[i++];
		if (!value || parse_positive(value, option) < 0)
			goto usage;
	}
	if (argc - i != 1 || parse_ipv4(argv[i], &target.sin_addr) < 0)
		goto usage;
	fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, IPPROTO_ICMP);
	if (fd < 0) {
		perror("ping socket");
		return 2;
	}
	result = ping(fd, argv[i], &target, count, timeout);
	close(fd);
	return result;

usage:
	fprintf(stderr, "usage: ping [-c count] [-W seconds] IPv4\n");
	return 2;
}
