#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <fsd/protocol.h>
#include <namespace/namespace.h>

// Use files by their full paths, whichever filesystem of a namespace they are on. Paths
// must be as for namespace_find, and without a slash at the end unless they are "/".
// Most of these return an fsd_status.
//
// The entries are directories which the namespace adds, and so are those above them. If
// no filesystem has a directory for one of the latter, it only exists here: it has
// CAP_SLOT_NULL as its channel and nothing but the names which lead to entries.

// Whether the path is that of an entry or above one, so it has to stay where it is.
bool namespace_is_fixed(const struct namespace_table* table, const char* path);

// As fsd_client_open. The attributes may be NULL.
int namespace_open(const struct namespace_table* table, const char* path,
                   uint32_t flags, uint32_t* channel, struct fsd_attr* attr);

// As fsd_client_readdir, for a directory which was opened with this path. Includes the
// names which the namespace adds.
int namespace_readdir(const struct namespace_table* table, const char* path,
                      uint32_t channel, uint64_t* cookie,
                      struct fsd_dirent* dirents, size_t max_dirents,
                      size_t* dirent_count);

// Fails if there is anything with that name. The channel and attributes may be NULL.
int namespace_create(const struct namespace_table* table, const char* path,
                     uint32_t type, uint32_t* channel, struct fsd_attr* attr);

int namespace_unlink(const struct namespace_table* table, const char* path,
                     uint32_t type);

// Fails with FSD_ERR_OTHER_FILESYSTEM if the file would have to be copied.
int namespace_rename(const struct namespace_table* table, const char* path,
                     const char* new_path);

// Write everything to the disks. Returns the first error, after trying all of them.
int namespace_sync(const struct namespace_table* table);
