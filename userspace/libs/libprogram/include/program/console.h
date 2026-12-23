#pragma once

#include <stddef.h>
#include <stdint.h>
#include <program/program.h>

// Programs which are used from a console start with these capabilities.

// Channel for text, used as in serial/client.h. Input is each key as it is typed,
// which is not shown unless the program sends it back.
#define PROGRAM_SLOT_CONSOLE 10
// Channel to the current directory, used as in fsd/client.h. Empty if there is no
// filesystem.
#define PROGRAM_SLOT_DIRECTORY 11
// Holds the arguments. Whoever started the program sees this close when it ends, so
// it has to be kept.
#define PROGRAM_SLOT_ARGUMENTS 12
// Frame with a struct clock_page, which can only be read. Empty if the machine has no
// supported clock. Check that before creating any capabilities, as they use up empty
// slots.
#define PROGRAM_SLOT_CLOCK 13

#define PROGRAM_MAX_ARGUMENTS 32

// These return a syscall error code.

// Start a loaded program and give it these capabilities, which the caller loses even
// if this fails, except for the clock, which is copied. The directory and clock may be
// CAP_SLOT_NULL. The first argument is the name of the program. Gives a channel which
// closes when the program ends. As with program_start, the program must not be used
// afterwards.
int program_start_console(const struct program* program, uint32_t console,
                          uint32_t directory, uint32_t clock,
                          const char* const* arguments, size_t count,
                          uint32_t* ended);

// Get the arguments of this program, once. They point to static memory.
int program_get_arguments(const char* arguments[PROGRAM_MAX_ARGUMENTS],
                          size_t* count);
