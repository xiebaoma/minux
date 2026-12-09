#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <minux/icmp.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define REQUIRE(expr) do { \
	if (!(expr)) { \
		int error = errno; \
		int tty = open("/dev/console", O_WRONLY); \
		if (tty >= 0) \
			dprintf(tty, "ICMP fail line %d errno=%d\n", __LINE__, error); \
		_exit(1); \
	} \
} while (0)

static const unsigned char payload[] = { 0x11, 0, 0xff };

static void readable(int fd)
{
	struct pollfd poll = { .fd = fd, .events = POLLIN };
	const struct timespec timeout = { .tv_sec = 1 };

	REQUIRE(ppoll(&poll, 1, &timeout, NULL) == 1 && poll.revents == POLLIN);
}

static ssize_t send_echo(int fd, const struct sockaddr_in *dest, const void *buf, size_t len)
{
	return sendto(fd, buf, len, 0, (const struct sockaddr *)dest, sizeof(*dest));
}

static unsigned int get_reply(int fd)
{
	unsigned char buf[ICMP_HEADER_LEN + sizeof(payload)];
	struct minux_icmp_echo header;
	struct sockaddr_in peer;
	socklen_t peer_len = sizeof(peer);

	readable(fd);
	REQUIRE(recvfrom(fd, buf, sizeof(buf), MSG_TRUNC, (struct sockaddr *)&peer, &peer_len) == sizeof(buf));
	memcpy(&header, buf, sizeof(header));
	REQUIRE(header.type == ICMP_ECHOREPLY && !header.code && ntohs(header.seq) == 7);
	REQUIRE(!memcmp(buf + sizeof(header), payload, sizeof(payload)));
	REQUIRE(peer_len == sizeof(peer) && peer.sin_family == AF_INET && !peer.sin_port &&
		ntohl(peer.sin_addr.s_addr) == INADDR_LOOPBACK);
	return ntohs(header.id);
}

int main(void)
{
	const struct sockaddr_in dest = { .sin_family = AF_INET, .sin_addr = { .s_addr = htonl(INADDR_LOOPBACK) } };
	struct sockaddr_in local = dest;
	unsigned char buf[ICMP_HEADER_LEN + sizeof(payload)];
	struct minux_icmp_echo header = { .type = ICMP_ECHO, .checksum = htons(0xffff), .id = htons(0xbeef), .seq = htons(7) };
	int a = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, IPPROTO_ICMP);
	int b = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, IPPROTO_ICMP);
	int spare = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, IPPROTO_ICMP);
	int udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);

	REQUIRE(a >= 0 && b >= 0 && spare >= 0 && udp >= 0);
	local.sin_port = htons(0x4a11);
	REQUIRE(bind(a, (const struct sockaddr *)&local, sizeof(local)) == 0);
	REQUIRE(bind(udp, (const struct sockaddr *)&local, sizeof(local)) == 0);
	REQUIRE(bind(b, (const struct sockaddr *)&local, sizeof(local)) == -1 && errno == EADDRINUSE);
	REQUIRE(recvfrom(a, buf, sizeof(buf), 0, NULL, NULL) == -1 && errno == EAGAIN);

	memcpy(buf, &header, sizeof(header));
	memcpy(buf + sizeof(header), payload, sizeof(payload));
	REQUIRE(send_echo(a, &dest, buf, ICMP_HEADER_LEN - 1) == -1 && errno == EINVAL);
	buf[0] = ICMP_ECHOREPLY;
	REQUIRE(send_echo(a, &dest, buf, sizeof(buf)) == -1 && errno == EINVAL);
	buf[0] = ICMP_ECHO;
	buf[1] = 1;
	REQUIRE(send_echo(a, &dest, buf, sizeof(buf)) == -1 && errno == EINVAL);
	buf[1] = 0;
	REQUIRE(send_echo(a, &dest, buf, sizeof(buf)) == sizeof(buf));
	REQUIRE(send_echo(b, &dest, buf, sizeof(buf)) == sizeof(buf));
	unsigned int other_id = get_reply(b);
	REQUIRE(other_id && other_id != 0x4a11 && get_reply(a) == 0x4a11);

	REQUIRE(dup3(a, 32, 0) == 32 && close(a) == 0);
	REQUIRE(bind(spare, (const struct sockaddr *)&local, sizeof(local)) == -1 && errno == EADDRINUSE);
	REQUIRE(send_echo(32, &dest, buf, sizeof(buf)) == sizeof(buf));
	readable(32);
	REQUIRE(close(32) == 0 && bind(spare, (const struct sockaddr *)&local, sizeof(local)) == 0);
	REQUIRE(recvfrom(spare, buf, sizeof(buf), 0, NULL, NULL) == -1 && errno == EAGAIN);
	REQUIRE(close(b) == 0 && close(spare) == 0 && close(udp) == 0);
	return 0;
}
