#pragma once

#include <stdbool.h>
#include <stddef.h>

// Let the user type a line, which is empty after Ctrl-C. Returns false once the
// console is gone.
bool line_read(char* line, size_t size);
