#pragma once

#include <stddef.h>
#include <stdint.h>

// Read `size` random bytes from an RNG driver over its channel. Loops in chunks
// of up to RNG_MAX_BYTES and handles short replies. Returns RNG_OK or a
// negative enum rng_status code.
int rng_read(uint32_t channel, void* data, size_t size);

// Open a separate client channel to the same RNG driver. Returns RNG_OK or a
// negative enum rng_status code.
int rng_clone(uint32_t channel, uint32_t* out_channel);
