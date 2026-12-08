#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define REQUIRE(expr) do { \
	if (!(expr)) { \
		int error = errno; \
		int tty = open("/dev/console", O_WRONLY); \
		if (tty >= 0) \
			dprintf(tty, "UDP fail line %d errno=%d\n", __LINE__, error); \
		_exit(1); \
	} \
} while (0)

static const struct timespec zero, brief = { .tv_nsec = 5000000 }, limit = { .tv_sec = 1 };

static struct sockaddr_in address(in_addr_t ip, in_port_t port)
{
	return (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = htons(port),
				    .sin_addr = { .s_addr = htonl(ip) } };
}

static int bind_to(int fd, const struct sockaddr_in *addr)
{
	return bind(fd, (const struct sockaddr *)addr, sizeof(*addr));
}

static int udp_socket(int flags)
{
	int fd = socket(AF_INET, SOCK_DGRAM | flags, IPPROTO_UDP);

	REQUIRE(fd >= 0);
	return fd;
}

static ssize_t send_packet(int fd, const void *buf, size_t len, const struct sockaddr_in *addr)
{
	return sendto(fd, buf, len, 0, (const struct sockaddr *)addr, sizeof(*addr));
}

static void wait_readable(int fd)
{
	struct pollfd pollfd = { .fd = fd, .events = POLLIN };

	REQUIRE(ppoll(&pollfd, 1, &limit, NULL) == 1 && pollfd.revents == POLLIN);
}

static void test_datagrams(void)
{
	const struct sockaddr_in loop = address(INADDR_LOOPBACK, 41001);
	struct sockaddr_in peer, peer_again;
	socklen_t peer_len = sizeof(peer);
	int receiver = udp_socket(SOCK_NONBLOCK);
	int sender = socket(AF_INET, SOCK_DGRAM, 0);
	struct pollfd pfd = { .fd = receiver, .events = POLLIN };
	char buf[8];

	REQUIRE(sender >= 0 && bind_to(receiver, &loop) == 0);
	REQUIRE(fcntl(receiver, F_GETFL) == (O_RDWR | O_NONBLOCK));
	REQUIRE(recvfrom(receiver, buf, sizeof(buf), 0, NULL, NULL) == -1 && errno == EAGAIN);
	REQUIRE(ppoll(&pfd, 1, &brief, NULL) == 0 && pfd.revents == 0);

	REQUIRE(send_packet(sender, NULL, 0, &loop) == 0);
	wait_readable(receiver);
	REQUIRE(recvfrom(receiver, NULL, 0, 0, (struct sockaddr *)&peer, &peer_len) == 0);
	REQUIRE(peer_len == sizeof(peer) && peer.sin_family == AF_INET &&
		ntohl(peer.sin_addr.s_addr) == INADDR_LOOPBACK && ntohs(peer.sin_port) >= 49152);
	REQUIRE(ppoll(&pfd, 1, &zero, NULL) == 0);

	REQUIRE(send_packet(sender, "abcdef", 6, &loop) == 6);
	REQUIRE(send_packet(sender, "next", 4, &loop) == 4);
	wait_readable(receiver);
	peer_len = sizeof(peer_again);
	REQUIRE(recvfrom(receiver, buf, 2, 0, (struct sockaddr *)&peer_again, &peer_len) == 2);
	REQUIRE(!memcmp(buf, "ab", 2) && peer_len == sizeof(peer_again) && !memcmp(&peer, &peer_again, sizeof(peer)));
	wait_readable(receiver);
	REQUIRE(recvfrom(receiver, buf, 2, MSG_TRUNC, NULL, NULL) == 4 && !memcmp(buf, "ne", 2));
	REQUIRE(recvfrom(receiver, buf, sizeof(buf), 0, NULL, NULL) == -1 && errno == EAGAIN);

	memset(&peer_again, 0x5a, sizeof(peer_again));
	peer_len = sizeof(peer_again.sin_family);
	REQUIRE(send_packet(sender, "x", 1, &loop) == 1);
	wait_readable(receiver);
	REQUIRE(recvfrom(receiver, buf, sizeof(buf), 0, (struct sockaddr *)&peer_again, &peer_len) == 1);
	REQUIRE(peer_len == sizeof(peer_again) && peer_again.sin_family == AF_INET &&
		peer_again.sin_port == 0x5a5aU && buf[0] == 'x');

	/* 隐式绑定的源端口可收回送的数据报。 */
	REQUIRE(send_packet(receiver, "r", 1, &peer) == 1);
	wait_readable(sender);
	REQUIRE(recvfrom(sender, buf, sizeof(buf), 0, NULL, NULL) == 1 && buf[0] == 'r');
	REQUIRE(close(receiver) == 0 && close(sender) == 0);
}

static void test_binding(void)
{
	const struct sockaddr_in any = address(INADDR_ANY, 41002);
	const struct sockaddr_in loop = address(INADDR_LOOPBACK, 41002);
	const struct sockaddr_in auto_bind = address(INADDR_LOOPBACK, 0);
	struct sockaddr_in peer;
	socklen_t peer_len = sizeof(peer);
	struct stat st;
	int server = udp_socket(0), replacement = udp_socket(0), sender = udp_socket(0);
	char buf;

	REQUIRE(bind_to(server, &any) == 0);
	REQUIRE(bind_to(replacement, &loop) == -1 && errno == EADDRINUSE);
	REQUIRE(fstat(server, &st) == 0 && S_ISSOCK(st.st_mode));
	REQUIRE(dup3(server, 32, 0) == 32 && fcntl(32, F_SETFL, O_NONBLOCK) == 0);
	REQUIRE(fcntl(server, F_GETFL) == (O_RDWR | O_NONBLOCK) && close(server) == 0);
	REQUIRE(bind_to(replacement, &loop) == -1 && errno == EADDRINUSE);
	REQUIRE(recvfrom(32, &buf, 1, 0, NULL, NULL) == -1 && errno == EAGAIN);
	REQUIRE(bind_to(sender, &auto_bind) == 0);
	REQUIRE(bind_to(sender, &auto_bind) == -1 && errno == EINVAL);
	REQUIRE(send_packet(sender, "a", 1, &loop) == 1);
	wait_readable(32);
	REQUIRE(recvfrom(32, &buf, 1, 0, (struct sockaddr *)&peer, &peer_len) == 1 && buf == 'a');
	REQUIRE(peer_len == sizeof(peer) && ntohs(peer.sin_port) >= 49152);

	/* 最后一次 close 必须释放绑定和仍排队的报文。 */
	REQUIRE(send_packet(sender, "b", 1, &loop) == 1);
	wait_readable(32);
	REQUIRE(close(32) == 0 && bind_to(replacement, &loop) == 0);
	REQUIRE(recvfrom(replacement, &buf, 1, MSG_DONTWAIT, NULL, NULL) == -1 && errno == EAGAIN);
	REQUIRE(close(replacement) == 0 && close(sender) == 0);
}

static void test_addresses(void)
{
	const struct sockaddr_in loop = address(INADDR_LOOPBACK, 41003);
	const struct sockaddr_in eth = address(0x0a00020fU, 41003);
	const struct sockaddr_in foreign = address(0x0a000202U, 41003);
	int a = udp_socket(0), b = udp_socket(0);
	struct sockaddr_in peer;
	socklen_t peer_len = sizeof(peer);
	char buf;

	REQUIRE(bind_to(a, &loop) == 0);
	REQUIRE(bind_to(b, &foreign) == -1 && errno == EADDRNOTAVAIL);
	if (bind_to(b, &eth) == 0) {
		REQUIRE(send_packet(a, "a", 1, &eth) == 1);
		wait_readable(b);
		REQUIRE(recvfrom(b, &buf, 1, 0, (struct sockaddr *)&peer, &peer_len) == 1 && buf == 'a');
		REQUIRE(peer.sin_addr.s_addr == loop.sin_addr.s_addr && peer.sin_port == loop.sin_port);
		REQUIRE(recvfrom(a, &buf, 1, MSG_DONTWAIT, NULL, NULL) == -1 && errno == EAGAIN);
	} else {
		REQUIRE(errno == EADDRNOTAVAIL);
	}
	REQUIRE(close(a) == 0 && close(b) == 0);
}

static void test_wait(void)
{
	const struct sockaddr_in loop = address(INADDR_LOOPBACK, 41004);
	int receiver = udp_socket(0), sender = udp_socket(0);
	int handoff[2];
	char buf;
	pid_t child;
	int status;

	REQUIRE(bind_to(receiver, &loop) == 0 && pipe(handoff) == 0);
	child = fork();
	REQUIRE(child >= 0);
	if (!child) {
		REQUIRE(nanosleep(&brief, NULL) == 0 && send_packet(sender, "p", 1, &loop) == 1);
		REQUIRE(read(handoff[0], &buf, 1) == 1 && nanosleep(&brief, NULL) == 0);
		REQUIRE(send_packet(sender, "r", 1, &loop) == 1);
		_exit(0);
	}
	/* fd 由 fork 共享，分别验证 ppoll 和阻塞 recvfrom 的唤醒。 */
	wait_readable(receiver);
	REQUIRE(recvfrom(receiver, &buf, 1, 0, NULL, NULL) == 1 && buf == 'p');
	REQUIRE(write(handoff[1], "x", 1) == 1);
	REQUIRE(recvfrom(receiver, &buf, 1, 0, NULL, NULL) == 1 && buf == 'r');
	REQUIRE(waitpid(child, &status, 0) == child && status == 0);
	REQUIRE(close(receiver) == 0 && close(sender) == 0);
	REQUIRE(close(handoff[0]) == 0 && close(handoff[1]) == 0);
}

static void test_interrupted_exit(void)
{
	const struct sockaddr_in loop = address(INADDR_LOOPBACK, 41005);
	int ready[2], status;
	pid_t child;
	char byte;

	REQUIRE(pipe(ready) == 0);
	child = fork();
	REQUIRE(child >= 0);
	if (!child) {
		int fd = udp_socket(0);

		REQUIRE(bind_to(fd, &loop) == 0 && write(ready[1], "R", 1) == 1);
		recvfrom(fd, &byte, 1, 0, NULL, NULL);
		_exit(1);
	}
	REQUIRE(read(ready[0], &byte, 1) == 1 && byte == 'R');
	REQUIRE(nanosleep(&brief, NULL) == 0 && kill(child, SIGINT) == 0);
	REQUIRE(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGINT);
	int fd = udp_socket(0);
	REQUIRE(bind_to(fd, &loop) == 0 && close(fd) == 0);
	REQUIRE(close(ready[0]) == 0 && close(ready[1]) == 0);
}

static void test_limits_and_errors(void)
{
	static unsigned char mtu_payload[1472];
	const struct sockaddr_in loop = address(INADDR_LOOPBACK, 41006);
	const struct sockaddr_in barrier = address(INADDR_LOOPBACK, 41007);
	int receiver = udp_socket(0), sender = udp_socket(0), pipefd[2];
	int marker = udp_socket(0);
	unsigned char byte;

	REQUIRE(bind_to(receiver, &loop) == 0 && bind_to(marker, &barrier) == 0 && pipe(pipefd) == 0);
	REQUIRE(socket(1, SOCK_DGRAM, 0) == -1 && errno == EAFNOSUPPORT);
	REQUIRE(socket(AF_INET, SOCK_STREAM, 0) == -1 && errno == ESOCKTNOSUPPORT);
	REQUIRE(socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP) == -1 && errno == EPROTONOSUPPORT);
	REQUIRE(bind_to(pipefd[0], &loop) == -1 && errno == ENOTSOCK);
	REQUIRE(recvfrom(-1, &byte, 1, MSG_DONTWAIT, NULL, NULL) == -1 && errno == EBADF);
	REQUIRE(bind(sender, NULL, sizeof(loop)) == -1 && errno == EFAULT);
	REQUIRE(send_packet(sender, NULL, 1, &loop) == -1 && errno == EFAULT);
	REQUIRE(send_packet(sender, mtu_payload, sizeof(mtu_payload) + 1, &loop) == -1 && errno == EMSGSIZE);
	REQUIRE(send_packet(sender, mtu_payload, sizeof(mtu_payload), &loop) == sizeof(mtu_payload));
	wait_readable(receiver);
	REQUIRE(recvfrom(receiver, &byte, 1, MSG_TRUNC, NULL, NULL) == sizeof(mtu_payload) && byte == 0);

	for (unsigned char i = 0; i < 20; i++)
		REQUIRE(send_packet(sender, &i, 1, &loop) == 1);
	/* 用同一收包 FIFO 上的后一份数据报确认网络线程已经处理完这一批。 */
	REQUIRE(send_packet(sender, NULL, 0, &barrier) == 0);
	wait_readable(marker);
	for (unsigned char i = 0; i < 16; i++)
		REQUIRE(recvfrom(receiver, &byte, 1, MSG_DONTWAIT, NULL, NULL) == 1 && byte == i);
	REQUIRE(recvfrom(receiver, &byte, 1, MSG_DONTWAIT, NULL, NULL) == -1 && errno == EAGAIN);
	REQUIRE(close(receiver) == 0 && close(sender) == 0);
	REQUIRE(close(marker) == 0);
	REQUIRE(close(pipefd[0]) == 0 && close(pipefd[1]) == 0);
}

int main(void)
{
	test_datagrams();
	test_binding();
	test_addresses();
	test_wait();
	test_interrupted_exit();
	test_limits_and_errors();
	return 0;
}
