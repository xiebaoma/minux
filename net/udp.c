#include <minux/errno.h>
#include <minux/fcntl.h>
#include <minux/fdtable.h>
#include <minux/fs.h>
#include <minux/irq.h>
#include <minux/poll.h>
#include <minux/skbuff.h>
#include <minux/slab.h>
#include <minux/stddef.h>
#include <minux/syscall.h>
#include <minux/uaccess.h>
#include <minux/wait.h>
#include "internal.h"

#define UDP_HEADER_LEN 8U
#define UDP_RX_LIMIT 16U
#define UDP_PORT_BUCKETS 64U
#define UDP_EPHEMERAL_FIRST 49152U
#define UDP_EPHEMERAL_LAST 65535U
#define SOCKADDR_MAX_LEN 128U

struct udp_endpoint {
	u32 addr;
	u16 port;
};

struct udp_datagram {
	struct list_head node;
	struct sk_buff *skb;
	struct udp_endpoint peer;
};

struct udp_socket {
	struct udp_socket *next_bound;
	struct udp_endpoint local;
	struct list_head rx;
	struct wait_queue readable;
	unsigned int queued;
	u64 ino;
};

/* 端口表、接收队列和共享绑定在单 hart 上由本地中断状态保护。 */
static struct udp_socket *bindings[UDP_PORT_BUCKETS];
static u16 next_ephemeral = UDP_EPHEMERAL_FIRST;
static u64 next_socket_ino;

_Static_assert(sizeof(struct minux_sockaddr_in) == 16 &&
	       offsetof(struct minux_sockaddr_in, port) == 2 &&
	       offsetof(struct minux_sockaddr_in, addr) == 4, "RV64 sockaddr_in layout");
_Static_assert(SOCK_NONBLOCK == O_NONBLOCK, "RV64 socket nonblocking flag");

static u16 udp_checksum(const u8 *udp, u16 len, u32 src, u32 dst)
{
	u8 pseudo[12];
	u32 sum;

	net_put_be32(pseudo, src);
	net_put_be32(pseudo + 4, dst);
	pseudo[8] = 0;
	pseudo[9] = IPPROTO_UDP;
	net_put_be16(pseudo + 10, len);
	sum = ((u16)~inet_checksum(pseudo, sizeof(pseudo))) + ((u16)~inet_checksum(udp, len));
	return ~(sum + (sum >> 16));
}

//port % 64 决定桶号
static struct udp_socket **port_bucket(u16 port)
{
	return &bindings[port % UDP_PORT_BUCKETS];
}

//在对应桶的冲突链上顺序查找，匹配条件是端口相等且地址兼容
static struct udp_socket *find_binding(u32 addr, u16 port)
{
	struct udp_socket *sock;

	for (sock = *port_bucket(port); sock; sock = sock->next_bound)
		if (sock->local.port == port && (!addr || !sock->local.addr || sock->local.addr == addr))
			return sock;
	return NULL;
}

//在 49152–65535 这个 IANA 动态端口区间里做循环扫描，
//从全局游标`next_ephemeral` 当前位置开始，每试一个端口就推进游标、绕回后继续，
//返回第一个未被`(addr, port)` 占用的端口；整个区间都满了就返回 0
static u16 ephemeral_port(u32 addr)
{
	for (unsigned int i = UDP_EPHEMERAL_FIRST; i <= UDP_EPHEMERAL_LAST; i++) {
		u16 port = next_ephemeral;

		next_ephemeral = port == UDP_EPHEMERAL_LAST ? UDP_EPHEMERAL_FIRST : port + 1U;
		if (!find_binding(addr, port))
			return port;
	}
	return 0;
}

//给一个socket找一个能用的端口，并绑定
static int bind_port(struct udp_socket *sock, u32 addr, u16 port)
{
	struct udp_socket **bucket;

	if (sock->local.port)
		return -EINVAL;
	if (port && find_binding(addr, port))
		return -EADDRINUSE;
	if (!port) {
		port = ephemeral_port(addr);
		if (!port)
			return -EADDRINUSE;
	}
	bucket = port_bucket(port);
	sock->local = (struct udp_endpoint){ .addr = addr, .port = port };
	sock->next_bound = *bucket;
	*bucket = sock;
	return 0;
}

static void free_datagram(struct udp_datagram *dgram)
{
	kfree_skb(dgram->skb);
	kfree(dgram);
}

//把刚收到的这个 UDP 包放进 已经存在的 某个 socket 的接收队列
void udp_input(struct sk_buff *skb, u32 src, u32 dst)
{
	const u8 *udp = skb->data;
	struct udp_socket *sock;
	struct udp_datagram *dgram;
	unsigned long irq;
	u16 len, port;

	if (skb_len(skb) < UDP_HEADER_LEN)
		goto drop;
	len = net_get_be16(udp + 4);
	port = net_get_be16(udp + 2);
	if (len < UDP_HEADER_LEN || len > skb_len(skb) || !port ||
	    (net_get_be16(udp + 6) && udp_checksum(udp, len, src, dst)))
		goto drop;
	irq = arch_local_irq_save();
	sock = find_binding(dst, port);
	if (!sock || sock->queued == UDP_RX_LIMIT)
		goto unlock_drop;
	dgram = kmalloc(sizeof(*dgram));
	if (!dgram)
		goto unlock_drop;
	dgram->peer = (struct udp_endpoint){ .addr = src, .port = net_get_be16(udp) };
	skb_trim(skb, len);
	skb_pull(skb, UDP_HEADER_LEN);
	dgram->skb = skb;
	list_add_tail(&dgram->node, &sock->rx);
	sock->queued++;
	wake_up_all(&sock->readable);
	arch_local_irq_restore(irq);
	return;

unlock_drop:
	arch_local_irq_restore(irq);
drop:
	kfree_skb(skb);
}

static int copy_endpoint_from_user(struct udp_endpoint *out, uintptr_t addr, unsigned int len)
{
	struct minux_sockaddr_in in;

	if (len < sizeof(in) || len > SOCKADDR_MAX_LEN)
		return -EINVAL;
	if (copy_from_user(&in, addr, sizeof(in)))
		return -EFAULT;
	if (in.family != AF_INET)
		return -EAFNOSUPPORT;
	out->addr = net_get_be32((const u8 *)&in.addr);
	out->port = net_get_be16((const u8 *)&in.port);
	return 0;
}

static int copy_endpoint_to_user(uintptr_t addr, uintptr_t addrlen, const struct udp_endpoint *peer)
{
	struct minux_sockaddr_in out = { .family = AF_INET };
	const int actual = sizeof(out);
	int supplied;
	int err;

	if (copy_from_user(&supplied, addrlen, sizeof(supplied)))
		return -EFAULT;
	if (supplied < 0)
		return -EINVAL;
	net_put_be16((u8 *)&out.port, peer->port);
	net_put_be32((u8 *)&out.addr, peer->addr);
	err = copy_to_user_exact(addr, &out, supplied < actual ? supplied : actual);
	return err ? err : copy_to_user_exact(addrlen, &actual, sizeof(actual));
}

static bool udp_readable(void *arg)
{
	const struct udp_socket *sock = arg;

	return !list_empty(&sock->rx);
}

static ssize_t udp_receive(struct file *file, uintptr_t buf, size_t len, unsigned int flags,
			   uintptr_t addr, uintptr_t addrlen)
{
	struct udp_socket *sock = file->private_data;
	struct udp_datagram *dgram;
	unsigned long irq = arch_local_irq_save();
	size_t total, copied;
	int err = 0;

	if (!udp_readable(sock)) {
		if ((file->flags & O_NONBLOCK) || (flags & MSG_DONTWAIT))
			err = -EAGAIN;
		else
			err = wait_event_interruptible(&sock->readable, udp_readable, sock);
	}
	if (err) {
		arch_local_irq_restore(irq);
		return err;
	}
	dgram = list_first_entry(&sock->rx, struct udp_datagram, node);
	list_del(&dgram->node);
	sock->queued--;
	arch_local_irq_restore(irq);

	/* 一次只取一个数据报。短缓冲区会丢弃余下负载。 */
	total = skb_len(dgram->skb);
	copied = total < len ? total : len;
	err = copy_to_user_exact(buf, dgram->skb->data, copied);
	if (!err && addr)
		err = copy_endpoint_to_user(addr, addrlen, &dgram->peer);
	free_datagram(dgram);
	return err ? err : (ssize_t)((flags & MSG_TRUNC) ? total : copied);
}

static ssize_t udp_read(struct file *file, uintptr_t buf, size_t len)
{
	return udp_receive(file, buf, len, 0, 0, 0);
}

static ssize_t udp_write(struct file *file, uintptr_t buf, size_t len)
{
	(void)file;
	(void)buf;
	(void)len;
	return -EDESTADDRREQ;
}

static unsigned int udp_poll(struct file *file, struct poll_table *table)
{
	struct udp_socket *sock = file->private_data;

	poll_wait(table, &sock->readable);
	return udp_readable(sock) ? POLLIN | POLLRDNORM : 0;
}

static void udp_stat(struct file *file, struct minux_stat *out)
{
	const struct udp_socket *sock = file->private_data;
	*out = (struct minux_stat){ .st_ino = sock->ino, .st_mode = S_IFSOCK | 0600, .st_nlink = 1 };
}

static void udp_release(struct file *file)
{
	struct udp_socket *sock = file->private_data;
	unsigned long irq = arch_local_irq_save();

	if (sock->local.port) {
		struct udp_socket **binding = port_bucket(sock->local.port);

		while (*binding != sock)
			binding = &(*binding)->next_bound;
		*binding = sock->next_bound;
	}
	/* 最后一个文件引用已消失，且协议层不能再找到这个端口。 */
	arch_local_irq_restore(irq);
	while (!list_empty(&sock->rx)) {
		struct udp_datagram *dgram = list_first_entry(&sock->rx, struct udp_datagram, node);

		list_del(&dgram->node);
		free_datagram(dgram);
	}
	kfree(sock);
}

static const struct stream_operations udp_ops = {
	.read = udp_read, .write = udp_write,
	.poll = udp_poll, .stat = udp_stat, .release = udp_release,
};

static int get_udp_file(int fd, struct file **out)
{
	struct file *file = fd_get_file(fd);

	if (!file)
		return -EBADF;
	if (file->stream != &udp_ops)
		return -ENOTSOCK;
	*out = file;
	return 0;
}

long sys_socket(int domain, int type, int protocol)
{
	struct udp_socket *sock;
	struct file *file;
	int fd;

	if (domain != AF_INET)
		return -EAFNOSUPPORT;
	if ((type & ~SOCK_NONBLOCK) != SOCK_DGRAM)
		return -ESOCKTNOSUPPORT;
	if (protocol && protocol != IPPROTO_UDP)
		return -EPROTONOSUPPORT;
	sock = kzalloc(sizeof(*sock));
	file = kmalloc(sizeof(*file));
	if (!sock || !file) {
		kfree(sock);
		kfree(file);
		return -ENOMEM;
	}
	INIT_LIST_HEAD(&sock->rx);
	init_wait_queue(&sock->readable);
	sock->ino = __atomic_add_fetch(&next_socket_ino, 1, __ATOMIC_RELAXED);
	*file = (struct file){ .stream = &udp_ops, .private_data = sock, .refs = 1,
			      .access = O_RDWR, .flags = type & SOCK_NONBLOCK };
	fd = fd_install(file);
	if (fd < 0)
		file_put(file);
	return fd;
}

long sys_bind(int fd, uintptr_t addr, unsigned int addrlen)
{
	struct file *file;
	struct udp_endpoint local;
	unsigned long irq;
	int err = get_udp_file(fd, &file);

	if (err)
		return err;
	err = copy_endpoint_from_user(&local, addr, addrlen);
	if (err)
		return err;
	if (local.addr && !ipv4_local(local.addr))
		return -EADDRNOTAVAIL;
	irq = arch_local_irq_save();
	err = bind_port(file->private_data, local.addr, local.port);
	arch_local_irq_restore(irq);
	return err;
}

static int send_source(struct udp_socket *sock, u32 dst, struct udp_endpoint *src)
{
	unsigned long irq = arch_local_irq_save();
	int err = ipv4_source(sock->local.addr, dst, &src->addr);

	if (!err && !sock->local.port && bind_port(sock, 0, 0))
		err = -EAGAIN;
	src->port = sock->local.port;
	arch_local_irq_restore(irq);
	return err;
}

long sys_sendto(int fd, uintptr_t buf, size_t len, unsigned int flags,
		uintptr_t dest, unsigned int addrlen)
{
	struct file *file;
	struct udp_endpoint src, dst;
	struct sk_buff *skb;
	u8 *udp;
	u16 total, checksum;
	int err = get_udp_file(fd, &file);

	if (err)
		return err;
	if (flags & ~MSG_DONTWAIT)
		return -ENOTSUP;
	if (len > IPV4_MTU - IPV4_HEADER_LEN - UDP_HEADER_LEN)
		return -EMSGSIZE;
	if (!dest)
		return -EDESTADDRREQ;
	err = copy_endpoint_from_user(&dst, dest, addrlen);
	if (err)
		return err;
	if (!dst.port)
		return -EINVAL;
	total = UDP_HEADER_LEN + len;
	skb = ipv4_alloc(total);
	if (!skb)
		return -ENOMEM;
	udp = skb_put(skb, total);
	if (copy_from_user(udp + UDP_HEADER_LEN, buf, len)) {
		kfree_skb(skb);
		return -EFAULT;
	}
	err = send_source(file->private_data, dst.addr, &src);
	if (err) {
		kfree_skb(skb);
		return err;
	}
	net_put_be16(udp, src.port);
	net_put_be16(udp + 2, dst.port);
	net_put_be16(udp + 4, total);
	net_put_be16(udp + 6, 0);
	checksum = udp_checksum(udp, total, src.addr, dst.addr);
	/* IPv4 UDP 的零校验字段表示未提供校验和。 */
	net_put_be16(udp + 6, checksum ? checksum : 0xffff);
	err = ipv4_output(skb, src.addr, dst.addr, IPPROTO_UDP, 0);
	return err ? err : (long)len;
}

long sys_recvfrom(int fd, uintptr_t buf, size_t len, unsigned int flags,
		  uintptr_t src, uintptr_t addrlen)
{
	struct file *file;
	int err = get_udp_file(fd, &file);

	if (err)
		return err;
	if (flags & ~(MSG_DONTWAIT | MSG_TRUNC))
		return -ENOTSUP;
	return udp_receive(file, buf, len, flags, src, addrlen);
}
