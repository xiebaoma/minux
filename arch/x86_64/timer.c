#include <minux/irq.h>
#include <minux/page.h>
#include <minux/printk.h>
#include <minux/task.h>
#include <minux/timer.h>
#include <minux/wait.h>
#include "acpi.h"
#include "cpu.h"
#include "hpet.h"
#include "timer.h"
#include "trap.h"

#define HPET_CONFIG 0x10
#define HPET_INTERRUPT_STATUS 0x20
#define HPET_COUNTER 0xf0
#define HPET_COUNTER_64_BIT (UINT64_C(1) << 13)
#define HPET_ENABLE UINT64_C(1)
#define HPET_LEGACY_ROUTING (UINT64_C(1) << 1)
#define HPET_TIMER_INTERRUPT_ENABLE (UINT64_C(1) << 2)
#define HPET_TIMER_FSB_ENABLE (UINT64_C(1) << 14)
#define FEMTOSECONDS_PER_NS 1000000ULL

#define LAPIC_VERSION 0x030
#define LAPIC_TASK_PRIORITY 0x080
#define LAPIC_EOI 0x0b0
#define LAPIC_SPURIOUS 0x0f0
#define LAPIC_LVT_CMCI 0x2f0
#define LAPIC_LVT_TIMER 0x320
#define LAPIC_LVT_THERMAL 0x330
#define LAPIC_LVT_PERF 0x340
#define LAPIC_LVT_LINT0 0x350
#define LAPIC_LVT_LINT1 0x360
#define LAPIC_LVT_ERROR 0x370
#define LAPIC_TIMER_INITIAL 0x380
#define LAPIC_TIMER_CURRENT 0x390
#define LAPIC_TIMER_DIVIDE 0x3e0
#define LAPIC_TIMER_DIVIDE_BY_16 0x3
#define LAPIC_SOFTWARE_ENABLE (1U << 8)
#define LAPIC_LVT_MASKED (1U << 16)
#define LAPIC_MASKED_ERROR_VECTOR 0xfe

#define PIC_MASTER_MASK 0x21
#define PIC_SLAVE_MASK 0xa1
#define CALIBRATION_NS (NSEC_PER_SEC / 20)
#define CALIBRATION_MAX_POLLS 10000000U
#define TICK_NS (NSEC_PER_SEC / TIMER_HZ)

static volatile uint64_t *hpet;
static volatile uint32_t *lapic;
static uint32_t hpet_period_fs;
static uint64_t hpet_mask, hpet_previous, hpet_elapsed;
static u64 lapic_hz, tick_boundary_ns;
static u64 wakeup_deadline_ns = TIMER_NO_DEADLINE;
static volatile unsigned long ticks;

static uint32_t lapic_read(unsigned int offset)
{
    return lapic[offset / sizeof(*lapic)];
}

static void lapic_write(unsigned int offset, uint32_t value)
{
    lapic[offset / sizeof(*lapic)] = value;
}

void x86_lapic_eoi(void)
{
    lapic_write(LAPIC_EOI, 0);
}

static void start_hpet(void)
{
    unsigned int count = x86_hpet_timer_count(hpet[0]);
    uint64_t config = hpet[HPET_CONFIG / sizeof(*hpet)] & ~(HPET_ENABLE | HPET_LEGACY_ROUTING);

    /* Quiesce the firmware's HPET events while taking over the main counter. */
    hpet[HPET_CONFIG / sizeof(*hpet)] = config;
    for (unsigned int timer = 0; timer < count; timer++) {
        unsigned int index = HPET_TIMER_CONFIG(timer) / sizeof(*hpet);

        hpet[index] &= ~(HPET_TIMER_INTERRUPT_ENABLE | HPET_TIMER_FSB_ENABLE);
    }
    hpet[HPET_INTERRUPT_STATUS / sizeof(*hpet)] = (uint32_t)hpet[HPET_INTERRUPT_STATUS / sizeof(*hpet)];
    hpet_mask = hpet[0] & HPET_COUNTER_64_BIT ? UINT64_MAX : UINT32_MAX;
    hpet_previous = hpet[HPET_COUNTER / sizeof(*hpet)] & hpet_mask;
    hpet_elapsed = 0;
    hpet[HPET_CONFIG / sizeof(*hpet)] = config | HPET_ENABLE;
}

u64 monotonic_time_ns(void)
{
    if (!hpet)
        return 0;

    /* The tick also samples a 32-bit counter, so wrap is tracked during idle. */
    unsigned long flags = arch_local_irq_save();
    uint64_t count = hpet[HPET_COUNTER / sizeof(*hpet)] & hpet_mask;
    uint64_t delta = (count - hpet_previous) & hpet_mask;

    if (__builtin_add_overflow(hpet_elapsed, delta, &hpet_elapsed))
        hpet_elapsed = UINT64_MAX;
    hpet_previous = count;
    u64 elapsed = hpet_elapsed;
    arch_local_irq_restore(flags);

    /* Split the multiplication so the intermediate in femtoseconds fits. */
    u64 fraction = elapsed % FEMTOSECONDS_PER_NS * hpet_period_fs / FEMTOSECONDS_PER_NS;
    u64 ns;

    if (__builtin_mul_overflow(elapsed / FEMTOSECONDS_PER_NS, hpet_period_fs, &ns) ||
        ns >= TIMER_NO_DEADLINE - fraction)
        return TIMER_NO_DEADLINE - 1;
    return ns + fraction;
}

static void prepare_lapic(bool legacy_pic)
{
    if (legacy_pic) {
        x86_outb(PIC_MASTER_MASK, 0xff);
        x86_outb(PIC_SLAVE_MASK, 0xff);
    }

    unsigned int max_lvt = (lapic_read(LAPIC_VERSION) >> 16) & 0xff;

    if (max_lvt >= 3)
        lapic_write(LAPIC_LVT_ERROR, LAPIC_LVT_MASKED | LAPIC_MASKED_ERROR_VECTOR);
    lapic_write(LAPIC_LVT_TIMER, LAPIC_LVT_MASKED | X86_VECTOR_LAPIC_TIMER);
    lapic_write(LAPIC_LVT_LINT0, lapic_read(LAPIC_LVT_LINT0) | LAPIC_LVT_MASKED);
    lapic_write(LAPIC_LVT_LINT1, lapic_read(LAPIC_LVT_LINT1) | LAPIC_LVT_MASKED);
    if (max_lvt >= 4)
        lapic_write(LAPIC_LVT_PERF, lapic_read(LAPIC_LVT_PERF) | LAPIC_LVT_MASKED);
    if (max_lvt >= 5)
        lapic_write(LAPIC_LVT_THERMAL, lapic_read(LAPIC_LVT_THERMAL) | LAPIC_LVT_MASKED);
    if (max_lvt >= 6)
        lapic_write(LAPIC_LVT_CMCI, lapic_read(LAPIC_LVT_CMCI) | LAPIC_LVT_MASKED);
    lapic_write(LAPIC_TASK_PRIORITY, 0);
    lapic_write(LAPIC_SPURIOUS, LAPIC_SOFTWARE_ENABLE | X86_VECTOR_LAPIC_SPURIOUS);
    lapic_write(LAPIC_TIMER_DIVIDE, LAPIC_TIMER_DIVIDE_BY_16);
}

static u64 calibrate_lapic(void)
{
    lapic_write(LAPIC_TIMER_INITIAL, UINT32_MAX);
    u64 start = monotonic_time_ns();
    uint32_t initial = lapic_read(LAPIC_TIMER_CURRENT);
    u64 elapsed = 0;

    for (unsigned int poll = 0; poll < CALIBRATION_MAX_POLLS; poll++) {
        elapsed = monotonic_time_ns() - start;
        if (elapsed >= CALIBRATION_NS)
            break;
        __asm__ volatile("pause");
    }
    uint32_t remaining = lapic_read(LAPIC_TIMER_CURRENT);
    lapic_write(LAPIC_TIMER_INITIAL, 0);

    if (elapsed < CALIBRATION_NS || !remaining || remaining >= initial)
        return 0;
    return ((u64)(initial - remaining) * NSEC_PER_SEC + elapsed / 2) / elapsed;
}

void timer_set_wakeup(u64 deadline)
{
    u64 now = monotonic_time_ns();
    u64 elapsed = now - tick_boundary_ns;
    u64 remaining_ns = elapsed < TICK_NS ? TICK_NS - elapsed : 0;

    if (deadline != TIMER_NO_DEADLINE) {
        u64 wait_ns = deadline > now ? deadline - now : 0;

        if (wait_ns < remaining_ns)
            remaining_ns = wait_ns;
    }

    /* Round up. An already-due event needs one count because zero stops the timer. */
    u64 count = (remaining_ns * lapic_hz + NSEC_PER_SEC - 1) / NSEC_PER_SEC;

    wakeup_deadline_ns = deadline;
    lapic_write(LAPIC_TIMER_INITIAL, count ? (uint32_t)count : 1);
}

const char *x86_timer_init(const struct x86_acpi_platform *platform)
{
    hpet = arch_phys_to_virt(platform->hpet_base);
    lapic = arch_phys_to_virt(platform->lapic_base);
    hpet_period_fs = platform->hpet_period_fs;

    prepare_lapic(platform->legacy_pic);
    start_hpet();
    lapic_hz = calibrate_lapic();
    if (lapic_hz < TIMER_HZ || lapic_hz > (u64)UINT32_MAX * TIMER_HZ)
        return "cannot calibrate LAPIC timer against HPET";

    pr_info("Minux: LAPIC timer calibrated=%llu Hz divide=16 tick=%u Hz\n", lapic_hz, TIMER_HZ);
    return NULL;
}

void x86_timer_start(void)
{
    tick_boundary_ns = monotonic_time_ns();
    lapic_write(LAPIC_LVT_TIMER, X86_VECTOR_LAPIC_TIMER);
    timer_set_wakeup(TIMER_NO_DEADLINE);
}

void x86_timer_interrupt(void)
{
    u64 now = monotonic_time_ns();
    u64 elapsed = now - tick_boundary_ns;
    bool tick_due = elapsed >= TICK_NS;
    bool reschedule = tick_due || now >= wakeup_deadline_ns;

    if (tick_due) {
        /* Keep the original 10 Hz phase after a late interrupt. */
        tick_boundary_ns = now - elapsed % TICK_NS;
        ticks++;
    }
    timer_set_wakeup(expire_timed_waits(now));
    /* Acknowledge the interrupt before possibly suspending its stack frame. */
    x86_lapic_eoi();
    if (reschedule)
        schedule();
}

unsigned long timer_ticks(void)
{
    return ticks;
}
