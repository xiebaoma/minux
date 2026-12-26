#include <minux/errno.h>
#include <minux/igc.h>
#include <minux/irq.h>
#include <minux/netdevice.h>
#include <minux/printk.h>
#include <minux/skbuff.h>
#include <minux/task.h>
#include <minux/timer.h>
#include <minux/wait.h>

#define IGC_POLL_NS (NSEC_PER_SEC / 1000)
#define IGC_RX_BATCH 32U

_Static_assert(IGC_RX_BATCH <= NET_RX_QUEUE_LIMIT, "igc RX batch fits netif queue");

static struct net_device eth0;
static struct wait_queue igc_wait;
static struct sk_buff *rx_spare;
static bool registered, poller_started, carrier_up, tx_kick;
static u64 tx_dropped, rx_dropped;

static bool igc_fatal_error(int err)
{
	return err == -EIO || err == -ENODEV;
}

static void igc_wake(void)
{
	unsigned long flags = arch_local_irq_save();

	tx_kick = true;
	wake_up_all(&igc_wait);
	arch_local_irq_restore(flags);
}

static bool igc_work_ready(void *arg)
{
	(void)arg;
	return tx_kick;
}

static void igc_net_log_stats(bool up, const struct igc_stats *stats)
{
	u64 xmit_drop = __atomic_load_n(&tx_dropped, __ATOMIC_RELAXED);
	u64 queue_drop = __atomic_load_n(&rx_dropped, __ATOMIC_RELAXED);

	pr_info("igc: eth0 link=%s TX submitted=%llu completed=%llu full=%llu aborted=%llu dropped=%llu "
		"RX received=%llu dropped=%llu recycled=%llu resets=%llu\n",
		up ? "up" : "down", stats->tx_submitted, stats->tx_completed,
		stats->tx_full, stats->tx_aborted, xmit_drop,
		stats->rx_received, stats->rx_dropped + queue_drop,
		stats->rx_recycled, stats->resets);
}

static int igc_xmit(struct net_device *dev, struct sk_buff *skb)
{
	int err = igc_tx_submit(skb->data, skb_len(skb));
	bool up = __atomic_load_n(&carrier_up, __ATOMIC_RELAXED);

	(void)dev;
	if (err)
		__atomic_fetch_add(&tx_dropped, 1, __ATOMIC_RELAXED);
	/* 仅在发送环满或发送路径率先观察到链路跳变时提前唤醒轮询线程；复位仍由线程执行。 */
	if (poller_started && (err == -EAGAIN || (!err && !up) || (err == -ENETDOWN && up)))
		igc_wake();
	/* 提交成功时帧已复制到 DMA 缓冲区，失败时也由这里消费 skb。 */
	kfree_skb(skb);
	return err;
}

int igc_net_poll_rx(void)
{
	/* 空轮询复用同一个空包，只有收到完整帧才交出所有权。 */
	struct sk_buff *skb;
	ssize_t len;
	int err;

	if (!registered)
		return -ENODEV;
	skb = rx_spare;
	if (!skb) {
		skb = alloc_skb(IGC_MAX_FRAME_LEN, 0);
		if (!skb)
			return -ENOMEM;
	}
	len = igc_poll_rx(skb->data, skb_tailroom(skb));
	if (!len) {
		rx_spare = skb;
		return 0;
	}
	rx_spare = NULL;
	if (len < 0) {
		kfree_skb(skb);
		return (int)len;
	}
	skb_put(skb, (size_t)len);
	err = netif_rx(&eth0, skb);
	if (err) {
		__atomic_fetch_add(&rx_dropped, 1, __ATOMIC_RELAXED);
		return err;
	}
	return 1;
}

static int igc_poll_once(unsigned int *received)
{
	int ret = igc_poll_tx();

	*received = 0;
	if (ret < 0)
		return ret;
	while (*received < IGC_RX_BATCH) {
		ret = igc_net_poll_rx();
		if (ret <= 0)
			break;
		(*received)++;
	}
	if (igc_fatal_error(ret))
		return ret;
	return igc_link_status();
}

static void igc_worker(void *arg)
{
	u64 last_resets = 0;

	(void)arg;
	for (;;) {
		unsigned long flags = arch_local_irq_save();

		tx_kick = false;
		arch_local_irq_restore(flags);

		unsigned int received;
		int link = igc_poll_once(&received);
		struct igc_stats stats;

		if (igc_fatal_error(link)) {
			__atomic_store_n(&carrier_up, false, __ATOMIC_RELAXED);
			if (link == -EIO && !igc_get_stats(&stats))
				igc_net_log_stats(false, &stats);
			kfree_skb(rx_spare);
			rx_spare = NULL;
			return;
		}

		bool up = __atomic_load_n(&carrier_up, __ATOMIC_RELAXED);
		bool link_changed = link >= 0 && (link > 0) != up;

		if (link_changed) {
			up = link > 0;
			__atomic_store_n(&carrier_up, up, __ATOMIC_RELAXED);
		}
		if (!igc_get_stats(&stats)) {
			bool reset_changed = stats.resets != last_resets;

			if (link_changed || reset_changed) {
				last_resets = stats.resets;
				igc_net_log_stats(up, &stats);
			}
		}

		if (received == IGC_RX_BATCH) {
			schedule();
			continue;
		}

		u64 delay = up ? IGC_POLL_NS : TICK_NS;

		wait_event_interruptible_until(&igc_wait, igc_work_ready, NULL,
					       monotonic_time_ns() + delay);
	}
}

static int igc_net_start(struct net_device *dev)
{
	int link = igc_link_status();

	(void)dev;
	if (igc_fatal_error(link))
		return 0;
	carrier_up = link > 0;
	if (!task_create_named("igc", igc_worker, NULL))
		return -ENOMEM;
	poller_started = true;
	pr_info("igc: eth0 polling started, link=%s\n", carrier_up ? "up" : "down");
	return 0;
}

void igc_net_register(void)
{
	int err;

	/* 控制器就绪即可注册，链路协商可能要等到插线后才完成。 */
	if (igc_get_mac(eth0.mac))
		return;
	init_wait_queue(&igc_wait);
	eth0.name = "eth0";
	eth0.type = NETDEV_ETHERNET;
	eth0.start = igc_net_start;
	eth0.xmit = igc_xmit;

	err = netdev_register(&eth0);
	if (err) {
		pr_warn("igc: cannot register eth0: %d\n", err);
		return;
	}
	registered = true;
	pr_info("igc: eth0 MAC=%02x:%02x:%02x:%02x:%02x:%02x\n",
		eth0.mac[0], eth0.mac[1], eth0.mac[2], eth0.mac[3], eth0.mac[4], eth0.mac[5]);
}

void igc_net_shutdown(void)
{
	struct igc_stats stats;

	if (!poller_started || igc_get_stats(&stats))
		return;
	poller_started = false;
	igc_net_log_stats(__atomic_load_n(&carrier_up, __ATOMIC_RELAXED), &stats);
}
