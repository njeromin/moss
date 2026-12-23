#include <namespace/files.h>

#include <string.h>
#include <common/syscall.h>
#include <fsd/client.h>

// Cookies from here on are for the names which the namespace adds. Those of
// filesystems are smaller.
#define ADDED_NAMES (1ULL << 62)

// Get the name in a directory which leads to an entry, if the entry is below it.
static bool get_name(const struct namespace_entry* entry, const char* directory,
                     const char** name, size_t* length) {
  // The root ends with a slash, unlike the others.
  size_t start = strcmp(directory, "/") == 0 ? 0 : strlen(directory);
  if (strncmp(entry->path, directory, start) != 0 ||
      entry->path[start] != '/' || entry->path[start + 1] == '\0') {
    return false;
  }
  *name = entry->path + start + 1;
  *length = 0;
  while ((*name)[*length] != '\0' && (*name)[*length] != '/') {
    ++*length;
  }
  return true;
}

// Find the first entry which the name in a directory leads to. Returns the count if
// there is none.
static size_t find_name(const struct namespace_table* table,
                        const char* directory, const char* name,
                        size_t length) {
  for (size_t i = 0; i < table->count; ++i) {
    const char* other;
    size_t other_length;
    if (get_name(&table->entries[i], directory, &other, &other_length) &&
        other_length == length && memcmp(other, name, length) == 0) {
      return i;
    }
  }
  return table->count;
}

static bool has_names(const struct namespace_table* table,
                      const char* directory) {
  const char* name;
  size_t length;
  for (size_t i = 0; i < table->count; ++i) {
    if (get_name(&table->entries[i], directory, &name, &length)) {
      return true;
    }
  }
  return false;
}

bool namespace_is_fixed(const struct namespace_table* table, const char* path) {
  for (size_t i = 0; i < table->count; ++i) {
    if (strcmp(table->entries[i].path, path) == 0) {
      return true;
    }
  }
  return has_names(table, path);
}

int namespace_open(const struct namespace_table* table, const char* path,
                   uint32_t flags, uint32_t* channel, struct fsd_attr* attr) {
  bool must_exist = has_names(table, path);
  if (must_exist) {
    // Whatever a filesystem has there only matters if it is a directory.
    if (flags & (FSD_OPEN_WRITE | FSD_OPEN_CREATE | FSD_OPEN_TRUNCATE)) {
      return FSD_ERR_IS_DIR;
    }
    flags |= FSD_OPEN_DIRECTORY;
  }
  const char* rest;
  const struct namespace_entry* entry = namespace_find(table, path, &rest);
  int status = entry != NULL
                   ? fsd_client_open(entry->channel, rest, flags, channel, attr)
                   : FSD_ERR_NOT_FOUND;
  if (must_exist && (status == FSD_ERR_NOT_FOUND || status == FSD_ERR_NOT_DIR ||
                     status == FSD_ERR_NOT_SUPPORTED)) {
    *channel = CAP_SLOT_NULL;
    if (attr != NULL) {
      *attr = (struct fsd_attr){.type = FSD_NODE_DIR, .permissions = 0555};
    }
    return FSD_SUCCESS;
  }
  return status;
}

// Get the added names, each of them once.
static size_t read_names(const struct namespace_table* table, const char* path,
                         uint64_t* cookie, struct fsd_dirent* dirents,
                         size_t max_dirents) {
  size_t found = 0;
  for (; found < max_dirents && *cookie - ADDED_NAMES < table->count;
       ++*cookie) {
    size_t i = (size_t)(*cookie - ADDED_NAMES);
    const char* name;
    size_t length;
    if (!get_name(&table->entries[i], path, &name, &length) ||
        length >= FSD_MAX_NAME_LEN ||
        find_name(table, path, name, length) != i) {
      continue;
    }
    struct fsd_dirent* dirent = &dirents[found++];
    // Some programs ignore names without an inode.
    dirent->inode = 1;
    dirent->type = FSD_NODE_DIR;
    dirent->name_len = (uint32_t)length;
    memcpy(dirent->name, name, length);
    dirent->name[length] = '\0';
  }
  return found;
}

int namespace_readdir(const struct namespace_table* table, const char* path,
                      uint32_t channel, uint64_t* cookie,
                      struct fsd_dirent* dirents, size_t max_dirents,
                      size_t* dirent_count) {
  *dirent_count = 0;
  while (channel != CAP_SLOT_NULL && *cookie < ADDED_NAMES) {
    size_t found;
    int status =
        fsd_client_readdir(channel, cookie, dirents, max_dirents, &found);
    if (status != FSD_SUCCESS) {
      return status;
    }
    if (found == 0) {
      break;
    }
    // Leave out what the namespace hides, which comes later.
    for (size_t i = 0; i < found; ++i) {
      size_t length = strnlen(dirents[i].name, sizeof(dirents[i].name));
      if (find_name(table, path, dirents[i].name, length) == table->count) {
        if (*dirent_count != i) {
          dirents[*dirent_count] = dirents[i];
        }
        ++*dirent_count;
      }
    }
    if (*dirent_count != 0) {
      return FSD_SUCCESS;
    }
  }
  if (*cookie < ADDED_NAMES) {
    *cookie = ADDED_NAMES;
  }
  *dirent_count = read_names(table, path, cookie, dirents, max_dirents);
  return FSD_SUCCESS;
}

// Open the directory which a path is in, and get the last name of the path.
static int open_parent(const struct namespace_table* table, const char* path,
                       uint32_t* channel, const char** name) {
  char parent[FSD_MAX_PATH_LEN];
  size_t length = strlen(path);
  if (length >= sizeof(parent)) {
    return FSD_ERR_NAME_TOO_LONG;
  }
  while (length != 0 && path[length - 1] != '/') {
    --length;
  }
  if (length == 0 || path[length] == '\0') {
    return FSD_ERR_INVALID_ARG;
  }
  *name = path + length;
  // Without its slash, unless it is the root.
  size_t parent_length = length > 1 ? length - 1 : length;
  memcpy(parent, path, parent_length);
  parent[parent_length] = '\0';
  return namespace_open(table, parent, FSD_OPEN_DIRECTORY, channel, NULL);
}

int namespace_create(const struct namespace_table* table, const char* path,
                     uint32_t type, uint32_t* channel, struct fsd_attr* attr) {
  if (namespace_is_fixed(table, path)) {
    return FSD_ERR_ALREADY_EXISTS;
  }
  uint32_t parent;
  const char* name;
  int status = open_parent(table, path, &parent, &name);
  if (status == FSD_SUCCESS && parent == CAP_SLOT_NULL) {
    return FSD_ERR_ACCESS_DENIED;  // There is no filesystem to put it on.
  }
  if (status == FSD_SUCCESS) {
    status = fsd_client_create(parent, name, type, channel, attr);
    fsd_client_close(parent);
  }
  return status;
}

int namespace_unlink(const struct namespace_table* table, const char* path,
                     uint32_t type) {
  if (namespace_is_fixed(table, path)) {
    return FSD_ERR_BUSY;
  }
  uint32_t parent;
  const char* name;
  int status = open_parent(table, path, &parent, &name);
  if (status == FSD_SUCCESS && parent == CAP_SLOT_NULL) {
    return FSD_ERR_NOT_FOUND;
  }
  if (status == FSD_SUCCESS) {
    status = fsd_client_unlink(parent, name, type);
    fsd_client_close(parent);
  }
  return status;
}

int namespace_rename(const struct namespace_table* table, const char* path,
                     const char* new_path) {
  if (namespace_is_fixed(table, path) || namespace_is_fixed(table, new_path)) {
    return FSD_ERR_BUSY;
  }
  const char* rest;
  const char* new_rest;
  const struct namespace_entry* entry = namespace_find(table, path, &rest);
  const struct namespace_entry* new_entry =
      namespace_find(table, new_path, &new_rest);
  if (entry == NULL || new_entry == NULL) {
    return FSD_ERR_NOT_FOUND;
  }
  return entry == new_entry ? fsd_client_rename(entry->channel, rest, new_rest)
                            : FSD_ERR_OTHER_FILESYSTEM;
}

int namespace_sync(const struct namespace_table* table) {
  int result = FSD_SUCCESS;
  for (size_t i = 0; i < table->count; ++i) {
    int status = fsd_client_sync(table->entries[i].channel);
    result = result == FSD_SUCCESS ? status : result;
  }
  return result;
}
