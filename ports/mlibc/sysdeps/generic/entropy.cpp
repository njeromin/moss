#include <errno.h>
#include <mlibc/all-sysdeps.hpp>
#include <mlibc/os.hpp>

extern "C" {
#include <program/console.h>
#include <rng/client.h>
#include <rng/protocol.h>
}

namespace {

bool has_rng = false;

} // namespace

namespace os {

void open_rng() {
	int err = sys_object_wait_one(PROGRAM_SLOT_RNG, SIGNAL_READABLE, 0, nullptr);
	has_rng = (err == SYS_OK || err == SYS_ERR_TIMED_OUT);
}

} // namespace os

namespace mlibc {

int Sysdeps<GetEntropy>::operator()(void *buffer, size_t length) {
	if (!has_rng)
		return ENOSYS;
	if (length == 0)
		return 0;
	int err = rng_read(PROGRAM_SLOT_RNG, buffer, length);
	if (err == RNG_OK)
		return 0;
	if (err == RNG_ERR_INVALID)
		return EINVAL;
	return EIO;
}

} // namespace mlibc
