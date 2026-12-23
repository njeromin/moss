#pragma once

#include <stdint.h>

// Read numbers from bytes, which do not have to be aligned.

uint32_t be32toh(const uint8_t bytes[4]);
uint64_t be64toh(const uint8_t bytes[8]);

// Not named like those above, as the headers of Linux have macros with such names.
uint16_t read_le16(const uint8_t bytes[2]);
uint32_t read_le32(const uint8_t bytes[4]);
