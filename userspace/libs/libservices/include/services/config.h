#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <common/syscall.h>

// Reader for per-service ".service" files, with one setting per line:
//   # Comments start like this.
//   program   shell
//   for       console
//   after     mounts console
//   uses      console clock rng mounts
//   memory    4M
//   restart   always
// Double quotes keep spaces, and can be around a part of a word.

enum service_device_kind {
  SERVICE_DEVICE_NONE = 0,
  SERVICE_DEVICE_DTB,
  SERVICE_DEVICE_PCI,
};

enum service_internal {
  SERVICE_INTERNAL_NONE = 0,
  SERVICE_INTERNAL_MOUNTS,
};

enum service_restart {
  SERVICE_RESTART_NEVER = 0,
  SERVICE_RESTART_ALWAYS,
};

struct service_string_list {
  char** items;
  size_t count;
  size_t capacity;
};

struct service_spec {
  char* name;
  char* program;
  enum service_device_kind device_kind;
  char* device_match;  // Compatible string for DTB, or "vvvv:dddd,..." for PCI drivers (NULL for pci bus enumerator).
  enum service_internal internal;
  struct service_string_list args;
  char* for_resource;
  struct service_string_list after;
  struct service_string_list needs;
  struct service_string_list provides;
  struct service_string_list uses;
  size_t memory_reserved;
  size_t memory_limit;
  enum service_restart restart;
  bool disabled;
};

typedef void (*service_config_error_fn)(unsigned line, const char* problem,
                                        void* context);

// Extract the service name from a "<name>.service" filename. Returns false if
// the filename does not end in ".service" or the stem is not a valid name.
bool service_filename_to_name(const char* filename, char* out, size_t out_size);

// Parse a single service file. text is modified in place, and all strings kept
// in spec are copied so text may be freed afterwards. Returns true on success
// (caller must later call service_spec_free), or false if any problem was found.
// Line 0 is passed to on_error for whole-file validation or memory errors.
bool service_spec_parse(const char* name, char* text, struct service_spec* spec,
                        service_config_error_fn on_error, void* context);

// Free all memory owned by spec and zero it.
void service_spec_free(struct service_spec* spec);

// Check whether a string list contains value.
bool service_string_list_contains(const struct service_string_list* list,
                                  const char* value);
