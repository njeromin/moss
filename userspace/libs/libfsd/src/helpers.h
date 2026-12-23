#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <string.h>
#include <fsd/protocol.h>

// Get the next component of a path. Returns 1 if there is one, 0 at the end of
// the path, or FSD_ERR_NAME_TOO_LONG.
static inline int fsd_path_next_component(const char* path, char* out_component,
                                          size_t max_component_len,
                                          const char** out_remaining) {
  if (path == NULL || out_component == NULL || max_component_len == 0) {
    return 0;
  }

  // Skip leading slashes
  while (*path == '/') {
    path++;
  }

  if (*path == '\0') {
    return 0;
  }

  size_t idx = 0;
  while (*path != '\0' && *path != '/') {
    if (idx + 1 >= max_component_len) {
      return FSD_ERR_NAME_TOO_LONG;
    }
    out_component[idx] = *path;
    idx++;
    path++;
  }
  out_component[idx] = '\0';

  // Skip consecutive trailing slashes
  while (*path == '/') {
    path++;
  }

  if (out_remaining != NULL) {
    if (*path == '\0') {
      *out_remaining = NULL;
    } else {
      *out_remaining = path;
    }
  }

  return 1;
}

// Whether a fixed-size field holds the name of something that can be created or
// removed.
static inline bool fsd_name_valid(const char name[FSD_MAX_NAME_LEN]) {
  size_t length = strnlen(name, FSD_MAX_NAME_LEN);
  if (length == 0 || length == FSD_MAX_NAME_LEN || strcmp(name, ".") == 0 ||
      strcmp(name, "..") == 0) {
    return false;
  }
  for (size_t i = 0; i < length; i++) {
    if (name[i] == '/') {
      return false;
    }
  }
  return true;
}
