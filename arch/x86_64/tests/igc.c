#include <minux/errno.h>
#include <minux/igc.h>
#include <minux/printk.h>
#include <minux/reboot.h>
#include <minux/string.h>
#include <minux/task.h>
#include <minux/timer.h>

/* Wire protocol shared with tools/igc_test.py. All lengths exclude the FCS. */
#define TEST_ETHERTYPE 0x88b5U
#define TEST_VERSION  1U
#define TEST_HEADER   26U
#define MIN_FRAME     60U
#define SHORT_FRAME   42U
#define WINDOW        32U
#define STREAM_FRAMES (16U * WINDOW)
#define FULL_ROUNDS   4U
#define LINK_FRAME    128U
#define IO_TIMEOUT    (10ULL * NSEC_PER_SEC)
#define PEER_TIMEOUT  (120ULL * NSEC_PER_SEC)
#define UNPLUG_TIMEOUT (60ULL * NSEC_PER_SEC)
#define REPLUG_TIMEOUT (90ULL * NSEC_PER_SEC)

_Static_assert(IGC_RING_COUNT == 64 && IGC_MAX_FRAME_LEN == 1514 && WINDOW < IGC_RING_COUNT,
               "update the Mac test protocol when changing ring or frame sizes");

enum test_kind {
    HELLO = 1, HELLO_ACK, SINGLE_TX, SINGLE_RX, STREAM_TX, STREAM_RX,
    FULL_TX, FULL_RX, LINK_ARM, LINK_ACK, LINK_PROBE, LINK_BEACON,
    LINK_BEACON_ACK, RECOVER_TX, RECOVER_RX, DONE,
};

static const u8 broadcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
static u8 mac[6], peer[6];
static u8 tx_frame[IGC_MAX_FRAME_LEN], rx_frame[IGC_MAX_FRAME_LEN];
static u8 expected_frame[IGC_MAX_FRAME_LEN];
static const char *stage;

static void begin(const char *name)
{
    stage = name;
    pr_info("[ RUN      ] igc-test %s\n", stage);
}

static _Noreturn void fail(const char *reason)
{
    pr_err("[  FAILED  ] igc-test %s: %s\n", stage, reason);
    igc_dump_state();
    machine_halt();
}

static void check(bool ok, const char *reason)
{
    if (!ok)
        fail(reason);
}

static void check_result(int actual, int expected, const char *reason)
{
    if (actual != expected) {
        pr_err("igc-test: %s returned %d, expected %d\n", reason, actual, expected);
        fail(reason);
    }
}

static struct igc_stats stats(void)
{
    struct igc_stats result;

    check_result(igc_get_stats(&result), 0, "get stats");
    return result;
}

static int link_state(void)
{
    int link = igc_link_status();

    if (link < 0) {
        pr_err("igc-test: link status error=%d\n", link);
        fail("read link status");
    }
    return link;
}

static void poll_tx(void)
{
    int ret = igc_poll_tx();

    if (ret < 0) {
        pr_err("igc-test: TX poll error=%d\n", ret);
        fail("poll TX completions");
    }
}

static size_t poll_rx(void)
{
    ssize_t len = igc_poll_rx(rx_frame, sizeof(rx_frame));

    if (len < 0) {
        pr_err("igc-test: RX poll error=%ld\n", len);
        fail("poll RX");
    }
    return (size_t)len;
}

static bool is_test_frame(size_t len)
{
    return len >= 14 && rx_frame[12] == (u8)(TEST_ETHERTYPE >> 8) && rx_frame[13] == (u8)TEST_ETHERTYPE;
}

/* Recycle background traffic while waiting for a physical link change. */
static void drain_background(void)
{
    for (unsigned int i = 0; i < IGC_RING_COUNT - 1; i++) {
        size_t len = poll_rx();

        if (!len)
            break;
        check(!is_test_frame(len), "unexpected test frame during link wait");
    }
}

static void drain_tx(void)
{
    u64 deadline = monotonic_time_ns() + IO_TIMEOUT;

    do {
        poll_tx();
        struct igc_stats s = stats();

        if (s.tx_completed + s.tx_aborted == s.tx_submitted)
            return;
        __asm__ volatile("pause");
    } while (monotonic_time_ns() < deadline);
    fail("TX completion timeout");
}

static void wait_for_link(u64 timeout)
{
    u64 deadline = monotonic_time_ns() + timeout;

    do {
        poll_tx();
        if (link_state())
            return;
        drain_background();
        task_idle_once();
    } while (monotonic_time_ns() < deadline);
    fail("link-up timeout");
}

/* Ethernet header, "MIGC", version, kind, big-endian sequence and length,
 * followed by a deterministic byte pattern covering the rest of the frame.
 */
static void make_frame(u8 *frame, const u8 *dst, const u8 *src,
                       enum test_kind kind, u32 seq, size_t len)
{
    memcpy(frame, dst, 6);
    memcpy(frame + 6, src, 6);
    frame[12] = (u8)(TEST_ETHERTYPE >> 8);
    frame[13] = (u8)TEST_ETHERTYPE;
    memcpy(frame + 14, "MIGC", 4);
    frame[18] = TEST_VERSION;
    frame[19] = (u8)kind;
    frame[20] = (u8)(seq >> 24);
    frame[21] = (u8)(seq >> 16);
    frame[22] = (u8)(seq >> 8);
    frame[23] = (u8)seq;
    frame[24] = (u8)(len >> 8);
    frame[25] = (u8)len;
    for (size_t i = TEST_HEADER; i < len; i++)
        frame[i] = (u8)(kind * 17U + seq * 31U + i * 13U);
}

static size_t data_length(enum test_kind kind, u32 seq)
{
    static const size_t sizes[] = { MIN_FRAME, 64, 127, 256, 512, 1024, IGC_MAX_FRAME_LEN };

    return sizes[(seq + kind) % (sizeof(sizes) / sizeof(sizes[0]))];
}

static int submit(const u8 *dst, enum test_kind kind, u32 seq, size_t len, size_t submit_len)
{
    make_frame(tx_frame, dst, mac, kind, seq, len);
    return igc_tx_submit(tx_frame, submit_len);
}

static void send_frame(enum test_kind kind, u32 seq, size_t len)
{
    int ret = submit(peer, kind, seq, len, len);

    if (ret) {
        pr_err("igc-test: TX kind=%u seq=%u length=%zu\n", kind, seq, len);
        check_result(ret, 0, "submit test frame");
    }
}

/* Ignore unrelated Ethernet traffic. The expected test frame itself must
 * match the complete header and every payload byte, in order.
 */
static size_t receive(u64 deadline, bool idle)
{
    while (monotonic_time_ns() < deadline) {
        poll_tx();
        size_t len = poll_rx();

        if (is_test_frame(len))
            return len;
        if (!len && idle)
            task_idle_once();
        else
            __asm__ volatile("pause");
    }
    return 0;
}

static void verify(size_t received, enum test_kind kind, u32 seq, size_t len)
{
    if (received != len) {
        pr_err("igc-test: RX kind=%u seq=%u length=%zu expected=%zu\n", kind, seq, received, len);
        fail("frame length mismatch");
    }
    make_frame(expected_frame, mac, peer, kind, seq, len);
    for (size_t i = 0; i < len; i++) {
        if (rx_frame[i] != expected_frame[i]) {
            pr_err("igc-test: RX kind=%u seq=%u byte=%zu actual=%02x expected=%02x\n",
                   kind, seq, i, rx_frame[i], expected_frame[i]);
            fail("frame contents mismatch");
        }
    }
}

static void expect(enum test_kind kind, u32 seq, size_t len, u64 deadline)
{
    for (;;) {
        size_t received = receive(deadline, false);

        if (!received) {
            pr_err("igc-test: waiting for RX kind=%u seq=%u length=%zu\n", kind, seq, len);
            fail("test frame receive timeout");
        }
        /* A retransmitted discovery beacon may have received a second ACK. */
        if (received >= TEST_HEADER && kind == SINGLE_RX && rx_frame[19] == HELLO_ACK) {
            verify(received, HELLO_ACK, 0, MIN_FRAME);
            continue;
        }
        if (received >= TEST_HEADER && kind == RECOVER_RX && rx_frame[19] == LINK_BEACON_ACK) {
            verify(received, LINK_BEACON_ACK, 0, MIN_FRAME);
            continue;
        }
        verify(received, kind, seq, len);
        return;
    }
}

static bool valid_peer(const u8 *address)
{
    static const u8 zero[6];

    return !(address[0] & 1) && memcmp(address, zero, 6) && memcmp(address, mac, 6);
}

static void handshake(bool reconnect)
{
    enum test_kind kind = reconnect ? LINK_BEACON : HELLO;
    enum test_kind ack = reconnect ? LINK_BEACON_ACK : HELLO_ACK;
    const u8 *dst = reconnect ? peer : broadcast;
    u64 deadline = monotonic_time_ns() + PEER_TIMEOUT;

    while (monotonic_time_ns() < deadline) {
        poll_tx();
        if (!link_state()) {
            task_idle_once();
            continue;
        }
        int ret = submit(dst, kind, 0, MIN_FRAME, MIN_FRAME);

        if (ret == -ENETDOWN || ret == -EAGAIN) {
            task_idle_once();
            continue;
        }
        check_result(ret, 0, "submit peer discovery frame");
        u64 retry = monotonic_time_ns() + NSEC_PER_SEC;
        size_t received = receive(retry < deadline ? retry : deadline, true);

        if (!received)
            continue;
        if (!reconnect) {
            check(received >= TEST_HEADER && valid_peer(rx_frame + 6), "invalid discovery peer");
            memcpy(peer, rx_frame + 6, sizeof(peer));
        }
        verify(received, ack, 0, MIN_FRAME);
        drain_tx();
        pr_info("igc-test: peer=%02x:%02x:%02x:%02x:%02x:%02x\n",
                peer[0], peer[1], peer[2], peer[3], peer[4], peer[5]);
        return;
    }
    fail("peer handshake timeout");
}

static void check_transfer(struct igc_stats before, unsigned int tx, unsigned int rx, unsigned int full)
{
    drain_tx();
    struct igc_stats after = stats();

    /* Receive counters include unrelated broadcasts on the direct link. */
    if (after.tx_submitted - before.tx_submitted != tx || after.tx_completed - before.tx_completed != tx ||
        after.tx_full - before.tx_full != full || after.tx_aborted != before.tx_aborted || after.resets != before.resets ||
        after.rx_received - before.rx_received < rx || after.rx_recycled - before.rx_recycled < rx) {
        pr_err("igc-test: expected TX=%u RX>=%u full=%u, got submitted=%llu completed=%llu RX=%llu recycled=%llu full=%llu aborted=%llu resets=%llu\n",
               tx, rx, full, after.tx_submitted - before.tx_submitted, after.tx_completed - before.tx_completed,
               after.rx_received - before.rx_received, after.rx_recycled - before.rx_recycled,
               after.tx_full - before.tx_full, after.tx_aborted - before.tx_aborted, after.resets - before.resets);
        fail("unexpected descriptor counters");
    }
    pr_info("[       OK ] igc-test %s TX=%u verified RX=%u recycled=%llu full=%u\n",
            stage, tx, rx, after.rx_recycled - before.rx_recycled, full);
}

static void test_single(void)
{
    begin("single frame and padding");
    struct igc_stats before = stats();

    /* The peer expects a 60-byte frame with zeroes after the 42 submitted bytes. */
    check_result(submit(peer, SINGLE_TX, 0, MIN_FRAME, SHORT_FRAME), 0, "submit short frame");
    expect(SINGLE_RX, 0, IGC_MAX_FRAME_LEN, monotonic_time_ns() + IO_TIMEOUT);
    check_transfer(before, 1, 1, 0);
}

static void test_stream(void)
{
    begin("continuous bidirectional frames");
    struct igc_stats before = stats();

    for (u32 start = 0; start < STREAM_FRAMES; start += WINDOW) {
        for (u32 seq = start; seq < start + WINDOW; seq++)
            send_frame(STREAM_TX, seq, data_length(STREAM_TX, seq));
        u64 deadline = monotonic_time_ns() + IO_TIMEOUT;

        for (u32 seq = start; seq < start + WINDOW; seq++)
            expect(STREAM_RX, seq, data_length(STREAM_RX, seq), deadline);
        drain_tx();
    }
    check_transfer(before, STREAM_FRAMES, STREAM_FRAMES, 0);
}

static void test_queue_full(void)
{
    begin("queue full and ring wraparound");
    struct igc_stats before = stats();

    for (u32 round = 0; round < FULL_ROUNDS; round++) {
        u32 base = round * IGC_RING_COUNT;
        struct igc_stats empty = stats();

        /* No completion polling until the 63 usable software slots are full. */
        for (u32 i = 0; i < IGC_RING_COUNT - 1; i++)
            send_frame(FULL_TX, base + i, data_length(FULL_TX, base + i));
        u32 rejected = base + IGC_RING_COUNT - 1;
        size_t len = data_length(FULL_TX, rejected);

        check_result(submit(peer, FULL_TX, rejected, len, len), -EAGAIN, "TX ring full");
        struct igc_stats full = stats();

        check(full.tx_submitted - empty.tx_submitted == IGC_RING_COUNT - 1 &&
              full.tx_completed == empty.tx_completed && full.tx_full == empty.tx_full + 1,
              "TX full accounting");
        drain_tx();
        send_frame(FULL_TX, rejected, len);

        /* The peer verifies all 64 outbound frames before sending its own burst. */
        u64 deadline = monotonic_time_ns() + IO_TIMEOUT;

        for (u32 seq = round * WINDOW; seq < (round + 1) * WINDOW; seq++)
            expect(FULL_RX, seq, data_length(FULL_RX, seq), deadline);
        drain_tx();
        pr_info("igc-test: full round %u/%u, TX -EAGAIN and reuse verified\n", round + 1, FULL_ROUNDS);
    }
    check_transfer(before, FULL_ROUNDS * IGC_RING_COUNT, FULL_ROUNDS * WINDOW, FULL_ROUNDS);
}

static void test_link_recovery(void)
{
    begin("physical link recovery");
    send_frame(LINK_ARM, 0, MIN_FRAME);
    expect(LINK_ACK, 0, MIN_FRAME, monotonic_time_ns() + IO_TIMEOUT);
    drain_tx();

    struct igc_stats before = stats();
    u32 probes = 1;

    send_frame(LINK_PROBE, 0, LINK_FRAME);
    pr_info("igc-test: UNPLUG Ethernet now; wait for the reconnect message (60s deadline)\n");
    u64 deadline = monotonic_time_ns() + UNPLUG_TIMEOUT;

    while (monotonic_time_ns() < deadline && link_state()) {
        poll_tx();
        drain_background();
        int ret = submit(peer, LINK_PROBE, probes, LINK_FRAME, LINK_FRAME);

        if (!ret)
            probes++;
        else if (ret != -ENETDOWN && ret != -EAGAIN)
            check_result(ret, 0, "submit link probe");
        task_idle_once();
    }
    check(!link_state(), "cable unplug timeout");
    check_result(submit(peer, LINK_PROBE, probes, LINK_FRAME, LINK_FRAME), -ENETDOWN, "TX with link down");
    drain_tx();
    struct igc_stats down = stats();
    u64 completed = down.tx_completed - before.tx_completed;
    u64 aborted = down.tx_aborted - before.tx_aborted;
    u64 resets = down.resets - before.resets;

    check(down.tx_submitted - before.tx_submitted == probes && completed + aborted == probes &&
          ((!aborted && !resets) || (resets && resets <= aborted)), "TX accounting after link loss");
    pr_info("igc-test: link down confirmed TX=-ENETDOWN, probes=%u completed=%llu aborted=%llu resets=%llu\n",
            probes, completed, aborted, resets);
    pr_info("igc-test: RECONNECT Ethernet now (90s deadline)\n");
    wait_for_link(REPLUG_TIMEOUT);
    check(igc_check_ready(), "queue configuration after reconnect");
    u8 restored[6];

    check_result(igc_get_mac(restored), 0, "MAC after reconnect");
    check(!memcmp(mac, restored, sizeof(mac)), "MAC changed after reconnect");
    handshake(true);

    before = stats();
    send_frame(RECOVER_TX, 0, IGC_MAX_FRAME_LEN);
    expect(RECOVER_RX, 0, MIN_FRAME, monotonic_time_ns() + IO_TIMEOUT);
    check_transfer(before, 1, 1, 0);
}

void x86_run_igc_tests(void)
{
    begin("reset and initialization");
    check_result(igc_get_mac(mac), 0, "initialized I226-V");
    check(igc_check_ready(), "PCI/MAC/queue readback");
    struct igc_stats initial = stats();
    const struct igc_stats zero = {0};

    check(!memcmp(&initial, &zero, sizeof(initial)), "initial software counters");
    pr_info("igc-test: MAC=%02x:%02x:%02x:%02x:%02x:%02x, waiting for link (120s deadline)\n",
            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    wait_for_link(PEER_TIMEOUT);
    pr_info("[       OK ] igc-test %s (PCI DMA, MAC, interrupt masks and queues)\n", stage);

    begin("Mac peer discovery");
    handshake(false);
    pr_info("[       OK ] igc-test %s\n", stage);
    test_single();
    test_stream();
    test_queue_full();
    test_link_recovery();

    begin("final confirmation");
    struct igc_stats before = stats();

    send_frame(DONE, 0, MIN_FRAME);
    check_transfer(before, 1, 0, 0);
    struct igc_stats final = stats();

    pr_info("Minux: x86 igc selftest passed TX submitted=%llu completed=%llu full=%llu aborted=%llu RX received=%llu dropped=%llu recycled=%llu resets=%llu\n",
            final.tx_submitted, final.tx_completed, final.tx_full, final.tx_aborted,
            final.rx_received, final.rx_dropped, final.rx_recycled, final.resets);
}
