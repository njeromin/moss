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

// The text has to stay, as the paths are in it.
static void apply(char* text, const char* name, bool ignore_root) {
  struct namespace_config config = {.text = text};
  struct namespace_rule rule;
  const char* problem;
  while (namespace_config_next(&config, &rule, &problem)) {
    if (problem == NULL && ignore_root && strcmp(rule.path, "/") == 0) {
      continue;
    }
    if (problem == NULL) {
      problem = apply_rule(&rule);
    }
    if (problem != NULL) {
      log_line("initd: %s line %u: %s", name, config.line, problem);
    }
  }
}

// Use the root from the arguments. Returns false if they do not have any.
static bool request_root(const char* arguments) {
  static const char path[] = "/ ";
  size_t length;
  const char* source = namespace_root_argument(arguments, &length);
  if (source == NULL) {
    return false;
  }
  const char* problem = "there is not enough memory";
  char* text = malloc(sizeof(path) + length);
  if (text != NULL) {
    // The same as a line in a file.
    memcpy(text, path, sizeof(path) - 1);
    memcpy(text + sizeof(path) - 1, source, length);
    text[sizeof(path) - 1 + length] = '\0';
    struct namespace_config config = {.text = text};
    struct namespace_rule rule;
    namespace_config_next(&config, &rule, &problem);
    if (problem == NULL) {
      problem = apply_rule(&rule);
    }
  }
  if (problem != NULL) {
    log_line("initd: root= in the boot arguments: %s", problem);
    doubtful = true;
  }
  return true;
}

static void apply_file(const struct cpio_file* file, bool ignore_root) {
  char* text = malloc(file->size + 1);
  if (text == NULL) {
    log_line("initd: not enough memory to read %s", file->name);
    return;
  }
  memcpy(text, file->data, file->size);
  text[file->size] = '\0';
  apply(text, file->name, ignore_root);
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
static void apply_root(uint32_t root) {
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
  apply(text, CONFIG_PATH, false);
}

void mounts_arrange(const char* arguments, const struct cpio_file* config) {
  bool requested = arguments != NULL && request_root(arguments);
  if (filesystem_count == 0) {
    return;
  }
  if (config != NULL) {
    apply_file(config, requested);
  }
  struct filesystem* root = find_path("/");
  // Programs could change the wrong disk if this was not the requested one.
  for (size_t i = 0; !requested && root == NULL && i < filesystem_count; ++i) {
    if (filesystems[i].path == NULL) {
      root = &filesystems[i];
      root->path = "/";
    }
  }
  if (root != NULL) {
    apply_root(root->channel);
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
