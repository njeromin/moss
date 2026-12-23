#include <namespace/namespace.h>

#include <string.h>

const struct namespace_entry*
namespace_find(const struct namespace_entry* entries, size_t count,
               const char* path, const char** rest) {
  const struct namespace_entry* best_entry = NULL;
  size_t best_length = 0;

  for (size_t i = 0; i < count; i++) {
    const struct namespace_entry* entry = &entries[i];

    // The root matches everything, as each path starts with its slash.
    size_t length = strcmp(entry->path, "/") == 0 ? 0 : strlen(entry->path);

    // Skip if the path doesn't start with this entry's path.
    if (strncmp(entry->path, path, length) != 0) {
      continue;
    }

    // Skip if the next char isn't a '/' or the end of the string.
    char next = path[length];
    if (next != '/' && next != '\0') {
      continue;  // Only part of a name matched, as in /mnt/usb2.
    }

    // The first match always counts, as the root's length is zero.
    if (best_entry == NULL || length > best_length) {
      best_entry = entry;
      best_length = length;
    }
  }

  // Nothing is left if the path is that of the entry itself.
  *rest = path[best_length] == '\0' ? "/" : path + best_length;

  return best_entry;
}
