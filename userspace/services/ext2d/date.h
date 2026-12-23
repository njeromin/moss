#pragma once

#include <stdint.h>

// Find the clock which ext2d was given. This must run before anything else creates
// capabilities, as they could use its slot if there is none.
void date_open(void);

// Get the nanoseconds since 1970, or zero if the date is not known.
uint64_t date_now(void);
