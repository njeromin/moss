#pragma once

#include <stddef.h>
#include <program/console.h>

// Use what the shell was started with, which has to stay where it is.
void commands_init(const struct program_startup* startup);

const char* commands_directory(void);

// Do what a line says. There is at least one argument.
void commands_run(const char* const* arguments, size_t count);
