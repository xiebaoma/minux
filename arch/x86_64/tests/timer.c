#include <minux/panic.h>
#include <minux/printk.h>
#include <minux/timer.h>

#define TEST_TICKS (TIMER_HZ + 1)
#define EXPECTED_INTERVAL_NS (NSEC_PER_SEC / TIMER_HZ)
#define INTERVAL_TOLERANCE_NS (EXPECTED_INTERVAL_NS / 5)

void x86_run_timer_tests(void)
{
    unsigned long initial_tick = timer_ticks();
    u64 start = monotonic_time_ns();
    u64 previous = start, samples[TEST_TICKS];
    unsigned int received = 0;
    u64 clock_reads = 0;

    while (received < TEST_TICKS) {
        /* Read time after observing a tick so this sample follows IRETQ. */
        unsigned long seen = timer_ticks() - initial_tick;
        u64 now = monotonic_time_ns();

        if (now < previous)
            panic("HPET time went backwards from %llu to %llu ns", previous, now);
        if (now - start > 3 * NSEC_PER_SEC)
            panic("LAPIC timer timed out after %u ticks", received);
        previous = now;
        clock_reads++;

        if (seen != received) {
            if (seen != received + 1)
                panic("LAPIC tick count jumped from %u to %lu", received, seen);
            samples[received++] = now;
        }
        __asm__ volatile("pause");
    }

    /* Log the samples after collecting them to keep COM1 out of the measurement. */
    u64 shortest = ULLONG_MAX, longest = 0;

    for (unsigned int i = 1; i < TEST_TICKS; i++) {
        u64 interval = samples[i] - samples[i - 1];

        if (interval < EXPECTED_INTERVAL_NS - INTERVAL_TOLERANCE_NS ||
            interval > EXPECTED_INTERVAL_NS + INTERVAL_TOLERANCE_NS)
            panic("LAPIC tick %u interval %llu ns exceeds the tolerance", i + 1, interval);
        if (interval < shortest)
            shortest = interval;
        if (interval > longest)
            longest = interval;
    }
    pr_info("Minux: x86 timer selftest passed ticks=%u span_ns=%llu min_interval_ns=%llu "
            "max_interval_ns=%llu monotonic_reads=%llu\n", received,
            samples[TEST_TICKS - 1] - samples[0], shortest, longest, clock_reads);
}
