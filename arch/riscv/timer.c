#include <asm/sbi.h>
#include <asm/timer.h>
#include <minux/panic.h>
#include <minux/task.h>
#include <minux/wait.h>

#define SIE_STIE (1UL << 5)

static u32 timebase_hz;
static u64 clock_start;
static u64 tick_interval, next_tick;
static volatile unsigned long ticks;

static u64 read_time(void)
{
	u64 now;

	/* time 是 CPU 的单调递增计数器，单位由 DTB 指定。 */
	asm volatile("rdtime %0" : "=r"(now));
	return now;
}

static u64 cycles_to_ns(u64 cycles)
{
	u64 fraction = (cycles % timebase_hz) * NSEC_PER_SEC / timebase_hz;
	u64 ns;

	if (__builtin_mul_overflow(cycles / timebase_hz, NSEC_PER_SEC, &ns) ||
	    ns >= TIMER_NO_DEADLINE - fraction)
		return TIMER_NO_DEADLINE - 1;
	return ns + fraction;
}

u64 monotonic_time_ns(void)
{
	if (!timebase_hz)
		return 0;
	return cycles_to_ns(read_time() - clock_start);
}

static u64 deadline_cycles(u64 deadline)
{
	/* 向上取整到硬件计数单位，避免截止时间被提前触发。 */
	u64 fraction = ((deadline % NSEC_PER_SEC) * timebase_hz + NSEC_PER_SEC - 1)
		       / NSEC_PER_SEC;
	u64 cycles;

	if (__builtin_mul_overflow(deadline / NSEC_PER_SEC, timebase_hz, &cycles) ||
	    __builtin_add_overflow(cycles, fraction, &cycles) ||
	    __builtin_add_overflow(cycles, clock_start, &cycles))
		return ULLONG_MAX;
	return cycles;
}

void timer_set_wakeup(u64 deadline)
{
	u64 next = next_tick;

	if (deadline != TIMER_NO_DEADLINE) {
		u64 wakeup = deadline_cycles(deadline);

		if (wakeup < next)
			next = wakeup;
	}
	if (sbi_set_timer(next))
		panic("failed to set timer event");
}

void timer_init(u32 frequency)
{
	if (frequency < TIMER_HZ)
		panic("invalid timebase frequency: %u", frequency);

	timebase_hz = frequency;
	clock_start = read_time();
	tick_interval = frequency / TIMER_HZ;
	next_tick = clock_start + tick_interval;
	timer_set_wakeup(TIMER_NO_DEADLINE);
	asm volatile("csrs sie, %0" : : "r"(SIE_STIE) : "memory");
}

void timer_handle_interrupt(bool user_tick)
{
	u64 now = read_time();

	/* 睡眠截止时间不改变周期 tick 的计数或相位。 */
	if (now >= next_tick) {
		u64 elapsed = (now - next_tick) / tick_interval + 1;

		next_tick += elapsed * tick_interval;
		ticks++;
		task_account_tick(user_tick);
	}
	timer_set_wakeup(expire_timed_waits(cycles_to_ns(now - clock_start)));
}

unsigned long timer_ticks(void)
{
	/* 当前只运行一个 hart；中断处理器是唯一写入者。 */
	return ticks;
}
