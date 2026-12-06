#include <minux/errno.h>
#include <minux/stddef.h>
#include <minux/syscall.h>
#include <minux/time.h>
#include <minux/timer.h>
#include <minux/uaccess.h>
#include <minux/wait.h>

_Static_assert(sizeof(struct minux_timespec) == 16, "minux_timespec ABI size");
_Static_assert(offsetof(struct minux_timespec, tv_nsec) == 8, "minux_timespec tv_nsec offset");

static struct minux_timespec ns_to_timespec(u64 ns)
{
	return (struct minux_timespec){ .tv_sec = ns / NSEC_PER_SEC, .tv_nsec = ns % NSEC_PER_SEC };
}

int time_make_deadline(const struct minux_timespec *req, u64 *start, u64 *deadline)
{
	if (req->tv_sec < 0 || req->tv_nsec < 0 || (u64)req->tv_nsec >= NSEC_PER_SEC)
		return -EINVAL;
	if (!req->tv_sec && !req->tv_nsec) {
		*start = *deadline = 0;
		return 0;
	}

	*start = monotonic_time_ns();
	if (__builtin_mul_overflow((u64)req->tv_sec, NSEC_PER_SEC, deadline) ||
	    __builtin_add_overflow(*deadline, (u64)req->tv_nsec, deadline) ||
	    __builtin_add_overflow(*deadline, *start, deadline) ||
	    *deadline == TIMER_NO_DEADLINE)
		*deadline = TIMER_NO_DEADLINE - 1;
	return 0;
}

struct minux_timespec time_remaining(const struct minux_timespec *req, u64 start)
{
	struct minux_timespec elapsed = ns_to_timespec(monotonic_time_ns() - start);
	struct minux_timespec left = {
		.tv_sec = req->tv_sec - elapsed.tv_sec,
		.tv_nsec = req->tv_nsec - elapsed.tv_nsec,
	};

	if (left.tv_nsec < 0) {
		left.tv_sec--;
		left.tv_nsec += (long long)NSEC_PER_SEC;
	}
	return left.tv_sec < 0 ? (struct minux_timespec){ 0 } : left;
}

int nanosleep_interruptible(const struct minux_timespec *req, struct minux_timespec *rem)
{
	u64 start, deadline;
	int err = time_make_deadline(req, &start, &deadline);

	if (err || !deadline)
		return err;
	err = wait_event_interruptible_until(NULL, NULL, NULL, deadline);
	if (err == -ETIMEDOUT)
		return 0;
	if (err == -EINTR && rem)
		*rem = time_remaining(req, start);
	return err;
}

long sys_clock_gettime(int clockid, uintptr_t result)
{
	struct minux_timespec time;

	if (clockid != CLOCK_MONOTONIC)
		return -EINVAL;
	time = ns_to_timespec(monotonic_time_ns());
	return copy_to_user_exact(result, &time, sizeof(time));
}

long sys_nanosleep(uintptr_t request, uintptr_t remaining)
{
	struct minux_timespec req, rem;
	int err;

	if (copy_from_user(&req, request, sizeof(req)))
		return -EFAULT;
	err = nanosleep_interruptible(&req, remaining ? &rem : NULL);
	if (err == -EINTR && remaining && copy_to_user_exact(remaining, &rem, sizeof(rem)))
		return -EFAULT;
	return err;
}
