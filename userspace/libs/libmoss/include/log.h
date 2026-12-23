#pragma once

// Print one line to the kernel console, truncated to DEBUG_LOG_MAX_BYTES. The
// kernel adds the newline. Supports %%, %s, %u and %x, with an optional zero
// padded width of one digit such as %04x.
__attribute__((format(printf, 1, 2))) void log_line(const char* format, ...);
