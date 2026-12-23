#pragma once

#include <stddef.h>

// Find out whether there is a filesystem.
void commands_init(void);

const char* commands_directory(void);

// Do what a line says. There is at least one argument.
void commands_run(const char* const* arguments, size_t count);
