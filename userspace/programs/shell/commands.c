#include "commands.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <syscall.h>
#include <fsd/client.h>
#include <program/console.h>
#include "console.h"
#include "run.h"
#include "text.h"

static bool has_filesystem;
// Channel to the root directory, if there is a filesystem.
static uint32_t root = CAP_SLOT_NULL;
static char directory[FSD_MAX_PATH_LEN] = "/";
// What the shell was started with. Programs get the same namespace.
static const struct program_startup* own;

static const char* describe(int status) {
  switch (status) {
    case FSD_ERR_NOT_FOUND:
      return "no such file or directory";
    case FSD_ERR_NOT_DIR:
      return "not a directory";
    case FSD_ERR_IS_DIR:
      return "is a directory";
    case FSD_ERR_IO:
      return "cannot use the disk";
    case FSD_ERR_NOT_SUPPORTED:
      return "links and special files are not supported";
    case FSD_ERR_NAME_TOO_LONG:
      return "name is too long";
    case FSD_ERR_NO_CONNECTION:
      return "the filesystem has stopped";
    case FSD_ERR_CORRUPT:
      return "the filesystem is damaged";
    case FSD_ERR_NO_SPACE:
      return "not enough space";
    case FSD_ERR_ALREADY_EXISTS:
      return "already exists";
    case FSD_ERR_NOT_EMPTY:
      return "directory is not empty";
    case FSD_ERR_READ_ONLY:
      return "the disk cannot be written to";
    case FSD_ERR_ACCESS_DENIED:
      return "is protected";
    case FSD_ERR_TOO_LARGE:
      return "file is too large";
    default:
      return "cannot be used";
  }
}

static void complain(const char* name, const char* problem) {
  console_start_line();
  console_print_name(name);
  console_print(": ");
  console_print(problem);
  console_print("\n");
}

// Get the full path for one given by the user, or explain why not.
static bool resolve(const char* path, char full_path[FSD_MAX_PATH_LEN]) {
  if (!has_filesystem) {
    complain(path, "there is no filesystem");
    return false;
  }
  if (text_resolve(directory, path, full_path, FSD_MAX_PATH_LEN) != 0) {
    complain(path, "name is too long");
    return false;
  }
  return true;
}

// Open a path given by the user, or explain why not. Also gives the full path if
// there is somewhere to put it.
static bool open(const char* path, uint32_t flags, uint32_t* channel,
                 struct fsd_attr* attr, char* full_path) {
  char buffer[FSD_MAX_PATH_LEN];
  if (full_path == NULL) {
    full_path = buffer;
  }
  if (!resolve(path, full_path)) {
    return false;
  }
  int status =
      fsd_client_open(root, full_path, flags, channel, attr);
  if (status != FSD_SUCCESS) {
    complain(path, describe(status));
  }
  return status == FSD_SUCCESS;
}

static const char* suffix(uint32_t type) {
  switch (type) {
    case FSD_NODE_DIR:
      return "/";
    case FSD_NODE_SYMLINK:
      return " (link)";
    case FSD_NODE_OTHER:
      return " (special)";
    default:
      return "";
  }
}

static void list(const char* path) {
  uint32_t channel;
  struct fsd_attr attr;
  if (!open(path, 0, &channel, &attr, NULL)) {
    return;
  }
  if (attr.type != FSD_NODE_DIR) {
    console_print_name(path);
    console_print("\n");
    fsd_client_close(channel);
    return;
  }
  uint64_t cookie = 0;
  while (!console_interrupted()) {
    static struct fsd_dirent entries[FSD_MAX_DIRENTS_PER_RESP];
    size_t count;
    int status = fsd_client_readdir(channel, &cookie, entries,
                                    FSD_MAX_DIRENTS_PER_RESP, &count);
    if (status != FSD_SUCCESS) {
      complain(path, describe(status));
      break;
    }
    if (count == 0) {
      break;
    }
    for (size_t i = 0; i < count; ++i) {
      console_print_name(entries[i].name);
      console_print(suffix(entries[i].type));
      console_print("\n");
    }
  }
  fsd_client_close(channel);
}

static void do_ls(const char* const* arguments, size_t count) {
  if (count == 1) {
    list(".");
  }
  for (size_t i = 1; i < count; ++i) {
    if (count > 2) {
      console_print_name(arguments[i]);
      console_print(":\n");
    }
    list(arguments[i]);
  }
}

static void do_cat(const char* const* arguments, size_t count) {
  for (size_t i = 1; i < count; ++i) {
    uint32_t channel;
    struct fsd_attr attr;
    if (!open(arguments[i], 0, &channel, &attr, NULL)) {
      continue;
    }
    static uint8_t data[FSD_MAX_PAYLOAD_LEN];
    int status = attr.type == FSD_NODE_DIR ? FSD_ERR_IS_DIR : FSD_SUCCESS;
    size_t size = 1;
    bool interrupted = false;
    for (uint64_t offset = 0; status == FSD_SUCCESS && size != 0;
         offset += size) {
      interrupted = console_interrupted();
      if (interrupted) {
        break;
      }
      status = fsd_client_read(channel, offset, data, sizeof(data), &size);
      if (status == FSD_SUCCESS) {
        console_write(data, size);
      }
    }
    if (status != FSD_SUCCESS) {
      complain(arguments[i], describe(status));
    }
    fsd_client_close(channel);
    if (interrupted) {
      return;
    }
  }
}

static void do_cd(const char* const* arguments, size_t count) {
  uint32_t channel;
  char path[FSD_MAX_PATH_LEN];
  if (count > 2) {
    console_print("cd: give one directory\n");
  } else if (open(count == 2 ? arguments[1] : "/", FSD_OPEN_DIRECTORY, &channel,
                  NULL, path)) {
    fsd_client_close(channel);
    strlcpy(directory, path, sizeof(directory));
  }
}

static void do_pwd(const char* const* arguments, size_t count) {
  (void)arguments;
  (void)count;
  console_print_name(directory);
  console_print("\n");
}

// Separate the last name of a full path from its directory. Returns NULL for the root.
static char* split(char* path) {
  char* name = NULL;
  for (char* c = path; *c != '\0'; ++c) {
    if (*c == '/') {
      name = c + 1;
    }
  }
  if (name == NULL || *name == '\0') {
    return NULL;
  }
  name[-1] = '\0';
  return name;
}

// Create or remove each of the paths.
static void change_each(const char* const* arguments, size_t count,
                        bool create, uint32_t type) {
  for (size_t i = 1; i < count; ++i) {
    char path[FSD_MAX_PATH_LEN];
    uint32_t parent;
    if (!resolve(arguments[i], path)) {
      continue;
    }
    const char* name = split(path);
    int status = FSD_ERR_INVALID_ARG;
    if (name != NULL) {
      status = fsd_client_open(root, path, FSD_OPEN_DIRECTORY,
                               &parent, NULL);
      if (status == FSD_SUCCESS) {
        status = create ? fsd_client_create(parent, name, type, NULL, NULL)
                        : fsd_client_unlink(parent, name, type);
        fsd_client_close(parent);
      }
    }
    if (status != FSD_SUCCESS) {
      complain(arguments[i], describe(status));
    }
  }
}

static void do_mkdir(const char* const* arguments, size_t count) {
  change_each(arguments, count, true, FSD_NODE_DIR);
}

static void do_rm(const char* const* arguments, size_t count) {
  change_each(arguments, count, false, FSD_NODE_FILE);
}

static void do_rmdir(const char* const* arguments, size_t count) {
  change_each(arguments, count, false, FSD_NODE_DIR);
}

// Get the full paths for a command with a source and a destination. If the destination
// is a directory, use the name of the source in there.
static bool get_paths(const char* const* arguments, size_t count,
                      char from[FSD_MAX_PATH_LEN], char to[FSD_MAX_PATH_LEN]) {
  if (count != 3) {
    complain(arguments[0], "give what there is, and where it should go");
    return false;
  }
  if (!resolve(arguments[1], from) || !resolve(arguments[2], to)) {
    return false;
  }
  uint32_t channel;
  if (fsd_client_open(root, to, FSD_OPEN_DIRECTORY, &channel,
                      NULL) != FSD_SUCCESS) {
    return true;
  }
  fsd_client_close(channel);
  char copy[FSD_MAX_PATH_LEN];
  char target[FSD_MAX_PATH_LEN];
  strlcpy(copy, from, sizeof(copy));
  strlcpy(target, to, sizeof(target));
  const char* name = split(copy);
  if (name != NULL &&
      text_resolve(target, name, to, FSD_MAX_PATH_LEN) != 0) {
    complain(arguments[2], "name is too long");
    return false;
  }
  return true;
}

static void do_mv(const char* const* arguments, size_t count) {
  char from[FSD_MAX_PATH_LEN];
  char to[FSD_MAX_PATH_LEN];
  if (!get_paths(arguments, count, from, to)) {
    return;
  }
  int status = fsd_client_rename(root, from, to);
  if (status == FSD_ERR_INVALID_ARG) {
    complain(arguments[1], "cannot be moved there");
  } else if (status != FSD_SUCCESS) {
    // It may be about either of them.
    uint32_t channel;
    bool missing = status == FSD_ERR_NOT_FOUND &&
                   fsd_client_open(root, from, 0, &channel,
                                   NULL) == FSD_SUCCESS;
    if (missing) {
      fsd_client_close(channel);
    }
    complain(arguments[missing || status != FSD_ERR_NOT_FOUND ? 2 : 1],
             describe(status));
  }
}

static int copy_data(uint32_t from, uint32_t to, bool* interrupted) {
  static uint8_t data[FSD_MAX_PAYLOAD_LEN];
  uint64_t offset = 0;
  for (;;) {
    *interrupted = console_interrupted();
    size_t size = 0;
    int status = *interrupted
                     ? FSD_SUCCESS
                     : fsd_client_read(from, offset, data, sizeof(data), &size);
    if (status != FSD_SUCCESS || size == 0) {
      return status;
    }
    for (size_t done = 0; done < size;) {
      size_t actual = 0;
      status = fsd_client_write(to, offset + done, data + done, size - done,
                                &actual);
      if (status != FSD_SUCCESS || actual == 0) {
        return status != FSD_SUCCESS ? status : FSD_ERR_IO;
      }
      done += actual;
    }
    offset += size;
  }
}

static void do_cp(const char* const* arguments, size_t count) {
  char from_path[FSD_MAX_PATH_LEN];
  char to_path[FSD_MAX_PATH_LEN];
  uint32_t from;
  uint32_t to;
  struct fsd_attr attr;
  struct fsd_attr other;
  if (!get_paths(arguments, count, from_path, to_path) ||
      !open(arguments[1], FSD_OPEN_READ, &from, &attr, NULL)) {
    return;
  }
  const char* problem = NULL;
  // Opening the destination empties it, which may not happen to the source.
  if (attr.type == FSD_NODE_DIR) {
    problem = "is a directory";
  } else if (fsd_client_open(root, to_path, 0, &to, &other) ==
             FSD_SUCCESS) {
    fsd_client_close(to);
    problem = other.inode == attr.inode ? "cannot be copied to itself" : NULL;
  }
  if (problem != NULL) {
    complain(arguments[1], problem);
    fsd_client_close(from);
    return;
  }
  int status =
      fsd_client_open(root, to_path,
                      FSD_OPEN_WRITE | FSD_OPEN_CREATE | FSD_OPEN_TRUNCATE, &to,
                      NULL);
  bool interrupted = false;
  if (status == FSD_SUCCESS) {
    status = copy_data(from, to, &interrupted);
    fsd_client_close(to);
  }
  if (status != FSD_SUCCESS) {
    complain(arguments[2], describe(status));
  } else if (interrupted) {
    complain(arguments[2], "only a part was copied");
  }
  fsd_client_close(from);
}

static void do_help(const char* const* arguments, size_t count) {
  (void)arguments;
  (void)count;
  console_print(
      "ls [path...]    list directories\n"
      "cat path...     show files\n"
      "cp from to      copy a file\n"
      "mv from to      rename or move a file or directory\n"
      "rm path...      delete files\n"
      "mkdir path...   create directories\n"
      "rmdir path...   delete empty directories\n"
      "cd [directory]  change the current directory\n"
      "pwd             show the current directory\n"
      "help            show this\n"
      "Anything else runs a program from /bin, or from any path with a slash.\n"
      "Ctrl-C stops a program or command. Ctrl-U clears the line.\n");
}

// Prepare the current directory and namespace of a program, or say why not.
static const char* prepare(struct program_startup* startup) {
  startup->directory = directory;
  startup->entry_count = 0;
  for (size_t i = 0; i < own->entry_count; ++i) {
    struct namespace_entry* entry = &startup->entries[i];
    entry->path = own->entries[i].path;
    int status = fsd_client_open(own->entries[i].channel, "/",
                                 FSD_OPEN_DIRECTORY | FSD_OPEN_NEW_CLIENT,
                                 &entry->channel, NULL);
    if (status != FSD_SUCCESS) {
      program_close_entries(startup);
      return describe(status);
    }
    ++startup->entry_count;
  }
  return NULL;
}

static void run_program(const char* const* arguments, size_t count) {
  const char* name = arguments[0];
  char path[FSD_MAX_PATH_LEN];
  bool is_path = false;
  for (const char* c = name; *c != '\0'; ++c) {
    is_path = is_path || *c == '/';
  }
  uint32_t file;
  struct fsd_attr attr;
  if (is_path) {
    if (!open(name, 0, &file, &attr, NULL)) {
      return;
    }
  } else {
    int status = FSD_ERR_NOT_FOUND;
    if (has_filesystem && *name != '\0' &&
        text_resolve("/bin", name, path, sizeof(path)) == 0) {
      status = fsd_client_open(root, path, 0, &file, &attr);
    }
    if (status != FSD_SUCCESS) {
      complain(name, status == FSD_ERR_NOT_FOUND || status == FSD_ERR_NOT_DIR
                         ? "unknown command, try help"
                         : describe(status));
      return;
    }
  }
  const char* problem;
  int exit_status = 0;
  if (attr.type != FSD_NODE_FILE) {
    fsd_client_close(file);
    problem = "is a directory";
  } else {
    struct program_startup startup = {.argument_count = count};
    memcpy(startup.arguments, arguments, count * sizeof(arguments[0]));
    problem = prepare(&startup);
    if (problem == NULL) {
      problem = run(file, attr.size, &startup, &exit_status);
    } else {
      fsd_client_close(file);
    }
  }
  if (problem != NULL) {
    complain(name, problem);
  } else if (exit_status != 0) {
    char text[TEXT_STATUS_SIZE];
    text_exit_status(exit_status, text);
    complain(name, text);
  }
}

void commands_init(const struct program_startup* startup) {
  own = startup;
  const char* rest;
  const struct namespace_entry* entry =
      namespace_find(startup->entries, startup->entry_count, "/", &rest);
  if (entry != NULL) {
    root = entry->channel;
  }
  if (startup->directory != NULL) {
    strlcpy(directory, startup->directory, sizeof(directory));
  }
  struct fsd_attr attr;
  has_filesystem = fsd_client_stat(root, &attr) == FSD_SUCCESS;
}

const char* commands_directory(void) {
  return directory;
}

void commands_run(const char* const* arguments, size_t count) {
  static const struct {
    const char* name;
    void (*run)(const char* const* arguments, size_t count);
  } commands[] = {
      {"cat", do_cat},     {"cd", do_cd}, {"cp", do_cp}, {"help", do_help},
      {"ls", do_ls},       {"mkdir", do_mkdir}, {"mv", do_mv},
      {"pwd", do_pwd},     {"rm", do_rm}, {"rmdir", do_rmdir},
  };

  for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
    if (strcmp(arguments[0], commands[i].name) == 0) {
      commands[i].run(arguments, count);
      return;
    }
  }
  run_program(arguments, count);
}
