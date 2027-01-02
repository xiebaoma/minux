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
#include "internal.h"
#include "socket.h"

#define DGRAM_RX_LIMIT 16U
#define SOCKADDR_MAX_LEN 128U

struct inet_datagram {
	struct list_head node;
	struct sk_buff *skb;
	struct inet_endpoint peer;
};

static u64 next_socket_ino;

_Static_assert(sizeof(struct minux_sockaddr_in) == 16 &&
	       offsetof(struct minux_sockaddr_in, port) == 2 &&
	       offsetof(struct minux_sockaddr_in, addr) == 4, "RV64 sockaddr_in layout");
_Static_assert(SOCK_NONBLOCK == O_NONBLOCK, "RV64 socket nonblocking flag");

void inet_dgram_enqueue(struct inet_dgram *sock, struct sk_buff *skb, struct inet_endpoint peer)
{
	struct inet_datagram *dgram = NULL;

	if (sock && sock->queued < DGRAM_RX_LIMIT)
		dgram = kmalloc(sizeof(*dgram));
	if (!dgram) {
		kfree_skb(skb);
		return;
	}
	dgram->peer = peer;
	dgram->skb = skb;
	list_add_tail(&dgram->node, &sock->rx);
	sock->queued++;
	wake_up_all(&sock->readable);
}

static void free_datagram(struct inet_datagram *dgram)
{
	kfree_skb(dgram->skb);
	kfree(dgram);
}

static int copy_endpoint_from_user(struct inet_endpoint *out, uintptr_t addr, unsigned int len)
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

static int copy_endpoint_to_user(uintptr_t addr, uintptr_t addrlen, const struct inet_endpoint *peer)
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

static bool dgram_readable(void *arg)
{
	const struct inet_dgram *sock = arg;

	return !list_empty(&sock->rx);
}

static ssize_t dgram_receive(struct file *file, uintptr_t buf, size_t len, unsigned int flags,
			     uintptr_t addr, uintptr_t addrlen)
{
	struct inet_dgram *sock = file->private_data;
	struct inet_datagram *dgram;
	unsigned long irq = arch_local_irq_save();
	size_t total, copied;
	int err = 0;

	if (!dgram_readable(sock)) {
		if ((file->flags & O_NONBLOCK) || (flags & MSG_DONTWAIT))
			err = -EAGAIN;
		else
			err = wait_event_interruptible(&sock->readable, dgram_readable, sock);
	}
	if (err) {
		arch_local_irq_restore(irq);
		return err;
	}
	dgram = list_first_entry(&sock->rx, struct inet_datagram, node);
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

static ssize_t dgram_read(struct file *file, uintptr_t buf, size_t len)
{
	return dgram_receive(file, buf, len, 0, 0, 0);
}

static ssize_t dgram_write(struct file *file, uintptr_t buf, size_t len)
{
	(void)file;
	(void)buf;
	(void)len;
	return -EDESTADDRREQ;
}

static unsigned int dgram_poll(struct file *file, struct poll_table *table)
{
	struct inet_dgram *sock = file->private_data;

	poll_wait(table, &sock->readable);
	return dgram_readable(sock) ? POLLIN | POLLRDNORM : 0;
}

static void dgram_stat(struct file *file, struct minux_stat *out)
{
	const struct inet_dgram *sock = file->private_data;

	*out = (struct minux_stat){ .st_ino = sock->ino, .st_mode = S_IFSOCK | 0600, .st_nlink = 1 };
}

static void dgram_release(struct file *file)
{
	struct inet_dgram *sock = file->private_data;
	unsigned long irq = arch_local_irq_save();

	if (sock->local.port)
		sock->ops->unbind(sock);
	arch_local_irq_restore(irq);
	while (!list_empty(&sock->rx)) {
		struct inet_datagram *dgram = list_first_entry(&sock->rx, struct inet_datagram, node);

		list_del(&dgram->node);
		free_datagram(dgram);
	}
	kfree(sock);
}

static struct stream_operations dgram_file_ops;

void net_socket_init(void)
{
	dgram_file_ops.read = dgram_read;
	dgram_file_ops.write = dgram_write;
	dgram_file_ops.poll = dgram_poll;
	dgram_file_ops.stat = dgram_stat;
	dgram_file_ops.release = dgram_release;
}

static int get_dgram_file(int fd, struct file **out)
{
	struct file *file = fd_get_file(fd);

	if (!file)
		return -EBADF;
	if (file->stream != &dgram_file_ops)
		return -ENOTSOCK;
	*out = file;
	return 0;
}

long sys_socket(int domain, int type, int protocol)
{
	const struct inet_dgram_ops *ops;
	struct inet_dgram *sock;
	struct file *file;
	int fd;

	if (domain != AF_INET)
		return -EAFNOSUPPORT;
	if ((type & ~SOCK_NONBLOCK) != SOCK_DGRAM)
		return -ESOCKTNOSUPPORT;
	switch (protocol) {
	case 0:
	case IPPROTO_UDP:
		ops = &udp_dgram_ops;
		break;
	case IPPROTO_ICMP:
		ops = &icmp_dgram_ops;
		break;
	default:
		return -EPROTONOSUPPORT;
	}
	sock = kzalloc(sizeof(*sock));
	file = kmalloc(sizeof(*file));
	if (!sock || !file) {
		kfree(sock);
		kfree(file);
		return -ENOMEM;
	}
	sock->ops = ops;
	INIT_LIST_HEAD(&sock->rx);
	init_wait_queue(&sock->readable);
	sock->ino = __atomic_add_fetch(&next_socket_ino, 1, __ATOMIC_RELAXED);
	*file = (struct file){ .stream = &dgram_file_ops, .private_data = sock, .refs = 1,
			      .access = O_RDWR, .flags = type & SOCK_NONBLOCK };
	mutex_init(&file->pos_lock);
	fd = fd_install(file);
	if (fd < 0)
		file_put(file);
	return fd;
}

long sys_bind(int fd, uintptr_t addr, unsigned int addrlen)
{
	struct file *file;
	struct inet_dgram *sock;
	struct inet_endpoint local;
	unsigned long irq;
	int err = get_dgram_file(fd, &file);

	if (err)
		return err;
	err = copy_endpoint_from_user(&local, addr, addrlen);
	if (err)
		return err;
	if (local.addr && !ipv4_local(local.addr))
		return -EADDRNOTAVAIL;
	sock = file->private_data;
	irq = arch_local_irq_save();
	err = sock->local.port ? -EINVAL : sock->ops->bind(sock, local);
	arch_local_irq_restore(irq);
	return err;
}

long sys_sendto(int fd, uintptr_t buf, size_t len, unsigned int flags,
		uintptr_t dest, unsigned int addrlen)
{
	struct file *file;
	struct inet_dgram *sock;
	struct inet_endpoint dst;
	struct sk_buff *skb;
	size_t header_len;
	u8 *data;
	int err = get_dgram_file(fd, &file);

	if (err)
		return err;
	if (flags & ~MSG_DONTWAIT)
		return -ENOTSUP;
	sock = file->private_data;
	header_len = sock->ops->header_len;
	if (len > IPV4_MTU - IPV4_HEADER_LEN - header_len)
		return -EMSGSIZE;
	if (!dest)
		return -EDESTADDRREQ;
	err = copy_endpoint_from_user(&dst, dest, addrlen);
	if (err)
		return err;
	skb = ipv4_alloc(header_len + len);
	if (!skb)
		return -ENOMEM;
	data = skb_put(skb, header_len + len);
	if (copy_from_user(data + header_len, buf, len)) {
		kfree_skb(skb);
		return -EFAULT;
	}
	err = sock->ops->send(sock, skb, dst);
	return err ? err : (long)len;
}

long sys_recvfrom(int fd, uintptr_t buf, size_t len, unsigned int flags,
		  uintptr_t src, uintptr_t addrlen)
{
	struct file *file;
	int err = get_dgram_file(fd, &file);

	if (err)
		return err;
	if (flags & ~(MSG_DONTWAIT | MSG_TRUNC))
		return -ENOTSUP;
	return dgram_receive(file, buf, len, flags, src, addrlen);
}
