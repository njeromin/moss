#pragma once

#include <stddef.h>
#include <stdint.h>

struct namespace_entry {
  const char* path;
  uint32_t channel;
};

// Not called namespace, as that is a keyword in C++.
struct namespace_table {
  const struct namespace_entry* entries;
  size_t count;
};

// Find the entry with the longest path which contains the given one, or NULL. The path
// must start with a slash and not contain "..". Sets rest to the path within the entry,
// which starts with a slash too and only matters if there is an entry.
const struct namespace_entry*
namespace_find(const struct namespace_table* table, const char* path,
               const char** rest);
