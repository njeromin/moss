#pragma once

#include <stddef.h>
#include <stdint.h>
#include <common/syscall.h>
#include <namespace/namespace.h>
#include <program/program.h>

// Programs which are used from a console start with these capabilities.

// Channel for text, used as in serial/client.h. Input is each key as it is typed,
// which is not shown unless the program sends it back.
#define PROGRAM_SLOT_CONSOLE 10
// Holds what program_get_startup returns. Whoever started the program sees this close
// when it ends, so it has to be kept.
#define PROGRAM_SLOT_STARTUP 12
// Frame with a struct clock_page, which can only be read. Empty if the machine has no
// supported clock. Check that before creating or receiving any capabilities, as they
// use up empty slots.
#define PROGRAM_SLOT_CLOCK 13
// Channel to an RNG driver, used as in rng/client.h. Empty if the machine has no
// supported RNG device. Check that before creating or receiving any capabilities, as
// they use up empty slots.
#define PROGRAM_SLOT_RNG 14

#define PROGRAM_MAX_ARGUMENTS 32
// All of their channels are sent in one message.
#define PROGRAM_MAX_ENTRIES CHANNEL_MAX_MESSAGE_CAPS

struct program_service {
  const char* name;
  uint32_t channel;
};

struct program_startup {
  size_t argument_count;
  const char* arguments[PROGRAM_MAX_ARGUMENTS];
  // Full path of the current directory, without "..".
  const char* directory;
  // The program's namespace. Each channel leads to a directory and is used as in
  // fsd/client.h. There are none without a filesystem.
  size_t entry_count;
  struct namespace_entry entries[PROGRAM_MAX_ENTRIES];
  // Named service capabilities granted to the program. Dynamically allocated by
  // program_get_startup when service_count > 0.
  size_t service_count;
  struct program_service* services;
};

// These return a syscall error code.

// Start a loaded program and give it these capabilities, which the caller loses even
// if this fails, except for the clock, which is copied and may be CAP_SLOT_NULL.
// The console and rng channels may also be CAP_SLOT_NULL, and are moved when given.
// That includes the entries' and services' channels. The first argument is the name
// of the program. Gives a channel which closes when the program ends. As with
// program_start, the program must not be used afterwards.
int program_start_console(const struct program* program, uint32_t console,
                          uint32_t clock, uint32_t rng,
                          const struct program_startup* startup,
                          uint32_t* ended);

// Close the entries' and services' channels, if they will not be given to a program
// after all.
void program_close_entries(const struct program_startup* startup);

// Get what this program was started with, once. The text and service list stay valid
// for the lifetime of the process.
int program_get_startup(struct program_startup* startup);

// Prefix used for connector channels handed to services that provide a resource
// (for example, "provide:display").
#define PROGRAM_PROVIDE_PREFIX "provide:"

// Find a named service capability from startup, or CAP_SLOT_NULL if not present.
uint32_t program_startup_service(const struct program_startup* startup,
                                 const char* name);

// Find a connector channel for a resource this service provides (looked up
// under PROGRAM_PROVIDE_PREFIX "<name>"), or CAP_SLOT_NULL if not present.
uint32_t program_startup_provided(const struct program_startup* startup,
                                  const char* name);
