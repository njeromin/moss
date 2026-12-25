#include "loader.h"

#include <log.h>
#include <stdlib.h>
#include <string.h>
#include <common/cpio.h>
#include <fsd/client.h>
#include <services/config.h>
#include "mounts.h"

#define MAX_SERVICE_FILE_SIZE (16 * 1024)
#define INITRAMFS_SERVICES_DIR "etc/services/"
#define DISK_SERVICES_DIR "/etc/services"

struct parse_log_context {
  const char* path;
  bool* doubtful;
};

static void log_parse_error(unsigned line, const char* problem, void* context) {
  const struct parse_log_context* ctx = context;
  if (line > 0) {
    log_line("initd: %s line %u: %s", ctx->path, line, problem);
  } else {
    log_line("initd: %s: %s", ctx->path, problem);
  }
  if (ctx->doubtful != NULL) {
    *ctx->doubtful = true;
  }
}

static void add_service_from_text(struct service_manager* manager,
                                  const char* name, const char* path,
                                  char* text, bool allow_override,
                                  bool* doubtful) {
  struct parse_log_context ctx = {
      .path = path,
      .doubtful = doubtful,
  };
  struct service_spec spec;
  if (!service_spec_parse(name, text, &spec, log_parse_error, &ctx)) {
    return;
  }
  enum service_add_result res =
      service_manager_add(manager, &spec, allow_override);
  if (res != SERVICE_ADD_OK) {
    const char* reason = "cannot register service";
    if (res == SERVICE_ADD_DUPLICATE) {
      reason = "duplicate service";
    } else if (res == SERVICE_ADD_ALREADY_STARTED) {
      reason = "service has already started";
    } else if (res == SERVICE_ADD_NO_MEM) {
      reason = "not enough memory";
    }
    log_line("initd: %s: %s", path, reason);
    if (doubtful != NULL) {
      *doubtful = true;
    }
    service_spec_free(&spec);
  }
}

void loader_load_initramfs(struct service_manager* manager,
                           const void* initramfs, size_t initramfs_size) {
  const size_t prefix_len = sizeof(INITRAMFS_SERVICES_DIR) - 1;
  size_t offset = 0;
  struct cpio_file file;
  while (cpio_next(initramfs, initramfs_size, &offset, &file) == 1) {
    if (strncmp(file.name, INITRAMFS_SERVICES_DIR, prefix_len) != 0) {
      continue;
    }
    const char* filename = file.name + prefix_len;
    char name[FSD_MAX_NAME_LEN];
    if (!service_filename_to_name(filename, name, sizeof(name))) {
      continue;
    }
    if (file.size > MAX_SERVICE_FILE_SIZE) {
      log_line("initd: %s: file is too large", file.name);
      continue;
    }
    char* copy = malloc(file.size + 1);
    if (copy == NULL) {
      log_line("initd: %s: not enough memory", file.name);
      continue;
    }
    memcpy(copy, file.data, file.size);
    copy[file.size] = '\0';
    add_service_from_text(manager, name, file.name, copy, false, NULL);
    free(copy);
  }
}

void loader_load_disk(struct service_manager* manager, bool* doubtful) {
  uint32_t dir;
  int status = mounts_open_root_dir(DISK_SERVICES_DIR, &dir);
  if (status == FSD_ERR_NOT_FOUND) {
    return;
  }
  if (status != FSD_SUCCESS) {
    log_line("initd: cannot open " DISK_SERVICES_DIR " (error -%u)",
             (unsigned)-status);
    if (doubtful != NULL) {
      *doubtful = true;
    }
    return;
  }

  uint64_t cookie = 0;
  struct fsd_dirent entries[FSD_MAX_DIRENTS_PER_RESP];
  for (;;) {
    size_t count = 0;
    status = fsd_client_readdir(dir, &cookie, entries, FSD_MAX_DIRENTS_PER_RESP,
                                &count);
    if (status != FSD_SUCCESS) {
      log_line("initd: cannot read " DISK_SERVICES_DIR " (error -%u)",
               (unsigned)-status);
      if (doubtful != NULL) {
        *doubtful = true;
      }
      break;
    }
    if (count == 0) {
      break;
    }
    for (size_t i = 0; i < count; ++i) {
      if (entries[i].type != FSD_NODE_FILE) {
        continue;
      }
      char name[FSD_MAX_NAME_LEN];
      if (!service_filename_to_name(entries[i].name, name, sizeof(name))) {
        continue;
      }
      char path[FSD_MAX_PATH_LEN];
      size_t dir_len = sizeof(DISK_SERVICES_DIR) - 1;
      size_t entry_len = strlen(entries[i].name);
      if (dir_len + 1 + entry_len + 1 > sizeof(path)) {
        continue;
      }
      memcpy(path, DISK_SERVICES_DIR, dir_len);
      path[dir_len] = '/';
      memcpy(path + dir_len + 1, entries[i].name, entry_len + 1);

      void* data = NULL;
      status = mounts_read_file(path, MAX_SERVICE_FILE_SIZE, &data, NULL);
      if (status != FSD_SUCCESS) {
        log_line("initd: cannot read %s (error -%u)", path, (unsigned)-status);
        if (doubtful != NULL) {
          *doubtful = true;
        }
        continue;
      }
      add_service_from_text(manager, name, path, data, true, doubtful);
      free(data);
    }
  }
  fsd_client_close(dir);
}
