#pragma once

#include <stddef.h>

// Split a line into arguments at spaces, in place. Quotes and backslashes keep
// spaces. Returns NULL, or what is wrong with the line.
const char* text_split(char* line, const char** arguments, size_t max,
                       size_t* count);

// Make a path absolute, resolving "." and "..". The directory has to be such a path
// already. Returns non-zero if the result does not fit.
int text_resolve(const char* directory, const char* path, char* result,
                 size_t size);
