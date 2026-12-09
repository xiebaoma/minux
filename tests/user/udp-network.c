#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* 与 tests/test_qemu_network.py 的宿主机数据报配对。 */
#define GUEST_PORT 42001U
#define GUEST_ADDR 0x0a00020fU
#define HOST_ADDR 0x0a000202U
#define INBOUND_SEED 0x31U
#define OUTBOUND_SEED 0xa7U

#define REQUIRE(expr) do { \
	if (!(expr)) { \
		int error = errno; \
		int tty = open("/dev/console", O_WRONLY); \
		if (tty >= 0) \
			dprintf(tty, "UDP network fail line %d errno=%d\n", __LINE__, error); \
		_exit(1); \
	} \
} while (0)

static const size_t lengths[] = { 17, 1472 };
static unsigned char expected[1472], received[1472];

static void make_payload(size_t len, unsigned int seed, uint16_t host_port)
{
	/* 前两个字节随数据报传入宿主机动态监听的端口。 */
	expected[0] = host_port >> 8;
	expected[1] = host_port;
	for (size_t i = 2; i < len; i++)
		expected[i] = (unsigned char)(seed + i * 17);
}

static struct sockaddr_in address(uint32_t ip, uint16_t port)
{
	return (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = htons(port),
				    .sin_addr = { .s_addr = htonl(ip) } };
}

static int udp_socket(void)
{
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, IPPROTO_UDP);

	REQUIRE(fd >= 0);
	return fd;
}

static void send_packet(int fd, const void *data, size_t len, const struct sockaddr_in *dest)
{
	REQUIRE(sendto(fd, data, len, 0, (const struct sockaddr *)dest, sizeof(*dest)) == (ssize_t)len);
}

static struct sockaddr_in receive_packet(int fd, size_t len)
{
	const struct timespec timeout = { .tv_sec = 3 };
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	struct sockaddr_in peer;
	socklen_t peer_len = sizeof(peer);

	REQUIRE(ppoll(&pfd, 1, &timeout, NULL) == 1 && pfd.revents == POLLIN);
	REQUIRE(recvfrom(fd, received, sizeof(received), MSG_TRUNC,
			 (struct sockaddr *)&peer, &peer_len) == (ssize_t)len);
	REQUIRE(peer_len == sizeof(peer) && peer.sin_family == AF_INET &&
		ntohl(peer.sin_addr.s_addr) == HOST_ADDR && peer.sin_port);
	return peer;
}

static void close_drained(int fd)
{
	REQUIRE(recvfrom(fd, received, sizeof(received), 0, NULL, NULL) == -1 && errno == EAGAIN);
	REQUIRE(close(fd) == 0);
}

static uint16_t receive_forwarded(void)
{
	static const char ready[] = "UDP network ready\n";
	const struct sockaddr_in local = address(GUEST_ADDR, GUEST_PORT);
	uint16_t host_port = 0;
	int fd = udp_socket();
	int tty = open("/dev/console", O_WRONLY);

	REQUIRE(tty >= 0 && bind(fd, (const struct sockaddr *)&local, sizeof(local)) == 0);
	REQUIRE(write_all(tty, ready, sizeof(ready) - 1) == 0 && close(tty) == 0);
	for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
		size_t len = lengths[i];
		struct sockaddr_in peer = receive_packet(fd, len);

		if (!i)
			host_port = (uint16_t)received[0] << 8 | received[1];
		REQUIRE(host_port && host_port != ntohs(peer.sin_port));
		make_payload(len, INBOUND_SEED, host_port);
		REQUIRE(!memcmp(received, expected, len));
		send_packet(fd, received, len, &peer);
	}
	close_drained(fd);
	return host_port;
}

static void send_to_host(uint16_t host_port)
{
	const struct sockaddr_in dest = address(HOST_ADDR, host_port);
	int fd = udp_socket();

	for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
		size_t len = lengths[i];

		make_payload(len, OUTBOUND_SEED, host_port);
		send_packet(fd, expected, len, &dest);
		struct sockaddr_in peer = receive_packet(fd, len);
		REQUIRE(peer.sin_port == dest.sin_port && !memcmp(received, expected, len));
	}
	close_drained(fd);
}

int main(void)
{
	send_to_host(receive_forwarded());
	return 0;
}
