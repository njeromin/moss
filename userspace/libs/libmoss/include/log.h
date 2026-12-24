#pragma once

// Print one line to the kernel console, truncated to DEBUG_LOG_MAX_BYTES. The
// kernel adds the newline. Supports %%, %s, %u and %x (with optional l, ll or z
// length modifiers and zero-padded width such as %04x or %08llx).
__attribute__((format(printf, 1, 2))) void log_line(const char* format, ...);
