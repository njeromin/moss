#include <errno.h>
#include <abi-bits/time.h>
#include <time.h>
#include <mlibc/all-sysdeps.hpp>
#include <mlibc/os.hpp>

namespace {

constexpr uint64_t second = 1000000000;

bool is_known(int clock) {
	// There is no source of the date yet, so real time starts at zero too.
	return clock == CLOCK_MONOTONIC || clock == CLOCK_REALTIME;
}

} // namespace

namespace os {

uint64_t to_timeout(const struct timespec *time) {
	if (!time)
		return TIMEOUT_FOREVER;
	if (time->tv_sec < 0)
		return 0;
	uint64_t seconds = time->tv_sec;
	if (seconds >= TIMEOUT_FOREVER / second)
		return TIMEOUT_FOREVER;
	return seconds * second + time->tv_nsec;
}

} // namespace os

namespace mlibc {

int Sysdeps<ClockGet>::operator()(int clock, time_t *secs, long *nanos) {
	uint64_t now;
	if (!is_known(clock))
		return EINVAL;
	if (int error = sys_clock_get(&now); error != SYS_OK)
		return os::from_syscall(error);
	*secs = now / second;
	*nanos = now % second;
	return 0;
}

int Sysdeps<ClockGetres>::operator()(int clock, time_t *secs, long *nanos) {
	if (!is_known(clock))
		return EINVAL;
	uint64_t frequency;
	if (int error = sys_clock_frequency(&frequency); error != SYS_OK)
		return os::from_syscall(error);
	// Rounded up, to not promise too much.
	uint64_t resolution = (second + frequency - 1) / frequency;
	*secs = resolution / second;
	*nanos = resolution % second;
	return 0;
}

int Sysdeps<Sleep>::operator()(clockid_t, time_t *secs, long *nanos) {
	if (*secs < 0 || *nanos < 0 || *nanos >= static_cast<long>(second))
		return EINVAL;
	// Nobody wakes this.
	uint32_t never = 0;
	struct timespec time = {.tv_sec = *secs, .tv_nsec = *nanos};
	int error = sys_futex_wait(&never, 0, os::to_timeout(&time));
	*secs = 0;
	*nanos = 0;
	return error == SYS_ERR_TIMED_OUT ? 0 : os::from_syscall(error);
}

} // namespace mlibc
