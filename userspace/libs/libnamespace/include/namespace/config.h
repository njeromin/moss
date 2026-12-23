#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <fsd/protocol.h>

// Reader for files which describe a namespace, with a path and what is there on each
// line:
//   # Comments start like this.
//   /home          label:home
//   "/mnt/my usb"  uuid:01234567-89ab-cdef-0123-456789abcdef
// Double quotes keep spaces, and can be around a part of a word.

enum namespace_source {
  NAMESPACE_LABEL,  // The filesystem with this label.
  NAMESPACE_UUID,
};

struct namespace_rule {
  const char* path;  // Absolute, without anything to resolve.
  enum namespace_source source;
  const char* label;
  uint8_t uuid[FSD_UUID_LEN];
};

struct namespace_config {
  char* text;     // What is left. This is changed, and rules point into it.
  unsigned line;  // Of the last rule, starting at one. Zero before the first.
};

// Read the next line which is not empty. Returns false at the end. Otherwise, the problem
// is NULL if there is a rule, or says what is wrong with the line.
bool namespace_config_next(struct namespace_config* config,
                           struct namespace_rule* rule, const char** problem);

// Find what follows "root=" in the arguments which the system was started with, such as
// "root=label:home". The last one counts. It has the same form as in a file, with quotes,
// and is not checked. Returns NULL if there is none.
const char* namespace_root_argument(const char* arguments, size_t* length);
