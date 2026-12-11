#include <minux/buddy.h>
#include <minux/errno.h>
#include <minux/ipv4.h>
#include <minux/netdevice.h>
#include <minux/selftest.h>
#include <minux/skbuff.h>
#include <minux/slab.h>
#include <minux/string.h>
#include <minux/task.h>
#include <minux/timer.h>
#include <minux/virtio_net.h>
#include "test.h"

#define QEMU_GATEWAY IPV4_ADDR(10, 0, 2, 2)

struct echo_probe {
	u32 dst;
	const void *data;
	size_t len;
	int result;
	bool done;
};

static void run_echo_probe(void *arg)
{
	struct echo_probe *probe = arg;

	probe->result = icmp_echo(probe->dst, 0x1234, 7, probe->data, probe->len,
				  monotonic_time_ns() + 3 * NSEC_PER_SEC);
	probe->done = true;
}

static int probe_echo(u32 dst, const void *data, size_t len)
{
	struct echo_probe probe = { .dst = dst, .data = data, .len = len };

	if (!task_create(run_echo_probe, &probe))
		return -ENOMEM;
	while (!probe.done)
		task_idle_once();
	return probe.result;
}

void test_ipv4(void)
{
	/* RFC 1071 示例，以及相同未对齐字节序列截断为奇数长度。 */
	static const u8 vector[] = { 0xff, 0x00, 0x01, 0xf2, 0x03, 0xf4, 0xf5, 0xf6, 0xf7 };
	static const u8 max_data[IPV4_MTU - IPV4_HEADER_LEN - 8] = { 0, 1, 2, 3, 0xff };
	struct net_device *eth = netdev_get_by_name("eth0");
	u64 pages = buddy_free_pages();
	size_t objects = slab_allocated_objects();

	check(inet_checksum(vector + 1, 8) == 0x220d, "IPv4: checksum RFC 1071 vector");
	check(inet_checksum(vector + 1, 7) == 0x2304, "IPv4: checksum odd unaligned data");
	check(probe_echo(IPV4_LOOPBACK, vector, sizeof(vector)) == 0,
	      "ICMP: loopback Echo Reply matches peer, ID, sequence and odd payload");
	check(probe_echo(IPV4_LOOPBACK, max_data, sizeof(max_data)) == 0,
	      "ICMP: loopback handles an IPv4 packet at the MTU");
	check(probe_echo(IPV4_LOOPBACK, max_data, sizeof(max_data) + 1) == -EMSGSIZE,
	      "IPv4: reject payload above the MTU");
	if (eth && eth->ipv4.addr)
		check(probe_echo(eth->ipv4.addr, vector, sizeof(vector)) == 0,
		      "IPv4: route the local Ethernet address through loopback");
	else
		check(probe_echo(QEMU_GATEWAY, vector, sizeof(vector)) == -ENETUNREACH,
		      "IPv4: reject external destination without a configured NIC");
	check(buddy_free_pages() == pages && slab_allocated_objects() == objects,
	      "IPv4: probes reclaim pages and slab objects");
}

void test_icmp_gateway(void)
{
	static const u8 payload[] = { 'm', 'i', 'n', 'u', 'x', 0, 0xff };
	u64 pages = buddy_free_pages();
	size_t objects = slab_allocated_objects();

	check(netdev_get_by_name("eth0") != NULL, "ICMP: QEMU user network supplied eth0");
	check(probe_echo(QEMU_GATEWAY, payload, sizeof(payload)) == 0,
	      "ICMP: receive a matching Echo Reply from 10.0.2.2");
	check(buddy_free_pages() == pages && slab_allocated_objects() == objects,
	      "ICMP: gateway exchange reclaims pages and slab objects");
}

struct arp_probe {
	u32 dst;
	u8 data;
	int result;
	bool done;
};

/* 与 test_uart_irq.py 原始链路端配对。253 是实验用 IPv4 协议号。 */
static int send_probe(u32 dst, u8 data, u64 deadline)
{
	struct sk_buff *skb = ipv4_alloc(1);

	if (!skb)
		return -ENOMEM;
	*skb_put(skb, 1) = data;
	return ipv4_output(skb, 0, dst, 253, deadline);
}

static void run_arp_probe(void *arg)
{
	struct arp_probe *probe = arg;

	probe->result = send_probe(probe->dst, probe->data, monotonic_time_ns() + 3 * NSEC_PER_SEC);
	probe->done = true;
}

void test_arp(void)
{
	struct arp_probe reply = { .dst = IPV4_ADDR(10, 0, 2, 99) };
	struct arp_probe timeout = { .dst = IPV4_ADDR(203, 0, 113, 7) };
	struct arp_probe retry = { .dst = IPV4_ADDR(203, 0, 113, 7), .data = 2 };
	u64 pages = buddy_free_pages();
	size_t objects = slab_allocated_objects();
	bool queued = true;
	bool started = task_create(run_arp_probe, &reply) != NULL;

	check(started, "ARP: start the first sender");
	if (!started)
		return;
	task_idle_once();
	for (u8 seq = 1; seq < 4; seq++)
		if (send_probe(reply.dst, seq, 0))
			queued = false;
	check(!reply.done && queued, "ARP: the first sender sleeps and other packets join its request");
	check(send_probe(reply.dst, 0xff, 0) == -ENOSPC, "ARP: bound the pending packet queue");
	test_puts("arp test: queued\n");
	while (!reply.done)
		task_idle_once();
	check(reply.result == 0, "ARP: a valid reply wakes the waiting sender");
	check(send_probe(reply.dst, 4, 0) == 0, "ARP: reuse the resolved MAC address");

	started = task_create(run_arp_probe, &timeout) != NULL;
	check(started, "ARP: start an off-link sender");
	if (!started)
		return;
	task_idle_once();
	check(!timeout.done && send_probe(timeout.dst, 1, 0) == 0,
	      "ARP: queue packets behind the default gateway");
	while (!timeout.done)
		task_idle_once();
	check(timeout.result == -ETIMEDOUT, "ARP: expiry wakes waiters with ETIMEDOUT");

	started = task_create(run_arp_probe, &retry) != NULL;
	check(started, "ARP: restart an off-link sender after expiry");
	if (!started)
		return;
	task_idle_once();
	check(!retry.done && send_probe(retry.dst, 3, 0) == 0,
	      "ARP: queue packets while re-resolving an expired gateway");
	test_puts("arp test: retry queued\n");
	while (!retry.done)
		task_idle_once();
	check(retry.result == 0, "ARP: fresh resolution after expiry wakes the waiting sender");
	check(send_probe(retry.dst, 4, 0) == 0, "ARP: reuse the re-resolved gateway MAC address");

	u64 drain_deadline = monotonic_time_ns() + NSEC_PER_SEC;

	while ((!selftest_net_queues_empty() || !virtio_net_tx_idle()) &&
	       monotonic_time_ns() < drain_deadline)
		task_idle_once();
	check(selftest_net_queues_empty() && virtio_net_tx_idle(),
	      "ARP: queues and virtio TX descriptors drain after re-resolution");
	check(buddy_free_pages() == pages && slab_allocated_objects() == objects,
	      "ARP: completed, expired and re-resolved queues reclaim all packets");
}
