#include "mounts.h"

#include <log.h>
#include <stdlib.h>
#include <string.h>
#include <fsd/client.h>
#include <namespace/config.h>

#define MAX_FILESYSTEMS PROGRAM_MAX_ENTRIES
#define MAX_CONFIG_SIZE (16 * 1024)
#define CONFIG_PATH "/etc/namespace"

struct filesystem {
  uint32_t channel;
  struct fsd_info info;
  const char* path;  // Where programs see it, or NULL if that is not known yet.
  char default_path[16];  // For those which are not in any file.
};

static struct filesystem filesystems[MAX_FILESYSTEMS];
static size_t filesystem_count;
static bool doubtful;

void mounts_add(uint32_t channel) {
  if (filesystem_count == MAX_FILESYSTEMS) {
    log_line("initd: not using this filesystem, as there are too many");
    fsd_client_close(channel);
    return;
  }
  struct filesystem* filesystem = &filesystems[filesystem_count++];
  filesystem->channel = channel;
  int status = fsd_client_info(channel, &filesystem->info);
  if (status != FSD_SUCCESS) {
    // It can still be used, but not be found by these.
    log_line("initd: cannot get the label of a filesystem (error -%u)",
             (unsigned)-status);
  }
}

static struct filesystem* find_path(const char* path) {
  for (size_t i = 0; i < filesystem_count; ++i) {
    if (filesystems[i].path != NULL && strcmp(filesystems[i].path, path) == 0) {
      return &filesystems[i];
    }
  }
  return NULL;
}

static bool matches(const struct filesystem* filesystem,
                    const struct namespace_rule* rule) {
  return rule->source == NAMESPACE_LABEL
             ? strcmp(filesystem->info.label, rule->label) == 0
             : memcmp(filesystem->info.uuid, rule->uuid, FSD_UUID_LEN) == 0;
}

// Returns NULL, or what is wrong. The rule is not used then, except for the root, as
// there has to be one.
static const char* apply_rule(const struct namespace_rule* rule) {
  struct filesystem* found = NULL;
  bool several = false;
  for (size_t i = 0; i < filesystem_count; ++i) {
    if (matches(&filesystems[i], rule)) {
      several = found != NULL;
      found = several ? found : &filesystems[i];
    }
  }
  if (found == NULL) {
    return "there is no such disk";
  }
  if (several && strcmp(rule->path, "/") != 0) {
    return "several disks are like this";
  }
  if (find_path(rule->path) != NULL) {
    return "there is another disk at this path";
  }
  // With two paths, copying a file to itself would not be noticed.
  if (found->path != NULL) {
    return "this disk has another path already";
  }
  found->path = rule->path;
  doubtful = doubtful || several;
  return several ? "several disks are like this, using the first" : NULL;
}

// Use a disk as the root, given like in a file. Returns NULL, or what is wrong.
static const char* apply_root(const char* source, size_t length) {
  static const char path[] = "/ ";
  char* text = malloc(sizeof(path) + length);
  if (text == NULL) {
    return "there is not enough memory";
  }
  memcpy(text, path, sizeof(path) - 1);
  memcpy(text + sizeof(path) - 1, source, length);
  text[sizeof(path) - 1 + length] = '\0';
  // The text has to stay, as the path is in it.
  struct namespace_config config = {.text = text};
  struct namespace_rule rule;
  const char* problem;
  namespace_config_next(&config, &rule, &problem);
  return problem != NULL ? problem : apply_rule(&rule);
}

// Find the root directory. Returns NULL if there is none. There is no default, as programs
// could change the wrong disk.
static struct filesystem* choose_root(const char* arguments) {
  size_t length;
  const char* source =
      arguments != NULL ? namespace_root_argument(arguments, &length) : NULL;
  const char* problem = NULL;
  if (source != NULL) {
    problem = apply_root(source, length);
  } else if (filesystem_count != 0) {
    problem = "it is missing";
  }
  if (problem != NULL) {
    log_line("initd: root= in the boot arguments: %s", problem);
    doubtful = true;
  }
  return find_path("/");
}

static int read_all(uint32_t channel, char* text, size_t size) {
  for (size_t offset = 0; offset < size;) {
    size_t actual = 0;
    int status =
        fsd_client_read(channel, offset, text + offset, size - offset, &actual);
    if (status != FSD_SUCCESS || actual == 0) {
      return status != FSD_SUCCESS ? status : FSD_ERR_IO;
    }
    offset += actual;
  }
  return FSD_SUCCESS;
}

// Use the file on the root filesystem, if there is one.
static void apply_file(uint32_t root) {
  uint32_t channel;
  struct fsd_attr attr;
  int status =
      fsd_client_open(root, CONFIG_PATH, FSD_OPEN_READ, &channel, &attr);
  if (status == FSD_ERR_NOT_FOUND) {
    return;
  }
  char* text = NULL;
  if (status == FSD_SUCCESS) {
    if (attr.type == FSD_NODE_DIR) {
      status = FSD_ERR_IS_DIR;
    } else if (attr.size > MAX_CONFIG_SIZE) {
      status = FSD_ERR_TOO_LARGE;
    } else if ((text = malloc(attr.size + 1)) == NULL) {
      status = FSD_ERR_NO_SPACE;
    } else {
      status = read_all(channel, text, attr.size);
    }
    fsd_client_close(channel);
  }
  if (status != FSD_SUCCESS) {
    log_line("initd: cannot read " CONFIG_PATH " (error -%u)",
             (unsigned)-status);
    free(text);
    return;
  }
  text[attr.size] = '\0';
  // The text has to stay, as the paths are in it.
  struct namespace_config config = {.text = text};
  struct namespace_rule rule;
  const char* problem;
  while (namespace_config_next(&config, &rule, &problem)) {
    if (problem == NULL) {
      problem = apply_rule(&rule);
    }
    if (problem != NULL) {
      log_line("initd: " CONFIG_PATH " line %u: %s", config.line, problem);
    }
  }
}

void mounts_arrange(const char* arguments) {
  struct filesystem* root = choose_root(arguments);
  if (root != NULL) {
    apply_file(root->channel);
  } else {
    log_line("initd: there is no root directory");
  }
  // Show the others too, so that nobody has to wonder where they are.
  char number = '1';
  for (size_t i = 0; i < filesystem_count; ++i) {
    struct filesystem* filesystem = &filesystems[i];
    while (filesystem->path == NULL) {
      strlcpy(filesystem->default_path, "/mnt/disk?",
              sizeof(filesystem->default_path));
      // There are fewer filesystems than digits.
      _Static_assert(MAX_FILESYSTEMS <= 9, "one digit is enough");
      filesystem->default_path[9] = number++;
      if (find_path(filesystem->default_path) == NULL) {
        filesystem->path = filesystem->default_path;
      }
    }
    log_line("initd: disk %u \"%s\" is at %s", (unsigned)i + 1,
             filesystem->info.label, filesystem->path);
  }
}

bool mounts_doubtful(void) {
  return doubtful;
}

bool mounts_has_root(void) {
  return find_path("/") != NULL;
}

int mounts_open_root_dir(const char* path, uint32_t* out_channel) {
  struct filesystem* root = find_path("/");
  if (root == NULL) {
    return FSD_ERR_NOT_FOUND;
  }
  return fsd_client_open(root->channel, path, FSD_OPEN_DIRECTORY, out_channel,
                         NULL);
}

int mounts_read_file(const char* path, size_t max_size, void** out_data,
                     size_t* out_size) {
  struct filesystem* root = find_path("/");
  if (root == NULL) {
    return FSD_ERR_NOT_FOUND;
  }
  uint32_t channel;
  struct fsd_attr attr;
  int status =
      fsd_client_open(root->channel, path, FSD_OPEN_READ, &channel, &attr);
  if (status != FSD_SUCCESS) {
    return status;
  }
  char* data = NULL;
  if (attr.type == FSD_NODE_DIR) {
    status = FSD_ERR_IS_DIR;
  } else if (attr.size > max_size) {
    status = FSD_ERR_TOO_LARGE;
  } else if ((data = malloc(attr.size + 1)) == NULL) {
    status = FSD_ERR_NO_SPACE;
  } else {
    status = read_all(channel, data, attr.size);
  }
  fsd_client_close(channel);
  if (status != FSD_SUCCESS) {
    free(data);
    return status;
  }
  data[attr.size] = '\0';
  *out_data = data;
  if (out_size != NULL) {
    *out_size = attr.size;
  }
  return FSD_SUCCESS;
}

void mounts_open(struct program_startup* startup) {
  for (size_t i = 0; i < filesystem_count; ++i) {
    struct namespace_entry* entry = &startup->entries[startup->entry_count];
    if (fsd_client_open(filesystems[i].channel, "/",
                        FSD_OPEN_DIRECTORY | FSD_OPEN_NEW_CLIENT,
                        &entry->channel, NULL) == FSD_SUCCESS) {
      entry->path = filesystems[i].path;
      ++startup->entry_count;
    } else {
      log_line("initd: cannot open %s", filesystems[i].path);
    }
  }
}

void mounts_sync(void) {
  for (size_t i = 0; i < filesystem_count; ++i) {
    int status = fsd_client_sync(filesystems[i].channel);
    if (status != FSD_SUCCESS) {
      log_line("initd: cannot sync %s (error -%u)", filesystems[i].path,
               (unsigned)-status);
    }
  }
}
