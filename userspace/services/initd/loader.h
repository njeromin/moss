#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <services/manager.h>

// Load all etc/services/*.service files from the initramfs.
void loader_load_initramfs(struct service_manager* manager,
                           const void* initramfs, size_t initramfs_size);

// Load and merge all /etc/services/*.service files from the mounted root disk.
// Sets *doubtful to true if any file could not be read or parsed.
void loader_load_disk(struct service_manager* manager, bool* doubtful);
