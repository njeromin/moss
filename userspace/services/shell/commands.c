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
static char directory[FSD_MAX_PATH_LEN] = "/";

static const char* describe(int status) {
  switch (status) {
    case FSD_ERR_NOT_FOUND:
      return "no such file or directory";
    case FSD_ERR_NOT_DIR:
      return "not a directory";
    case FSD_ERR_IS_DIR:
      return "is a directory";
    case FSD_ERR_IO:
      return "cannot read the disk";
    case FSD_ERR_NOT_SUPPORTED:
      return "links and special files are not supported";
    case FSD_ERR_NAME_TOO_LONG:
      return "name is too long";
    case FSD_ERR_NO_CONNECTION:
      return "the filesystem has stopped";
    case FSD_ERR_CORRUPT:
      return "the filesystem is damaged";
    case FSD_ERR_NO_SPACE:
      return "not enough memory";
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

// Open a path given by the user, or explain why not. Also gives the full path if
// there is somewhere to put it.
static bool open(const char* path, uint32_t flags, uint32_t* channel,
                 struct fsd_attr* attr, char* full_path) {
  char buffer[FSD_MAX_PATH_LEN];
  if (full_path == NULL) {
    full_path = buffer;
  }
  if (!has_filesystem) {
    complain(path, "there is no filesystem");
    return false;
  }
  if (text_resolve(directory, path, full_path, FSD_MAX_PATH_LEN) != 0) {
    complain(path, "name is too long");
    return false;
  }
  int status =
      fsd_client_open(PROGRAM_SLOT_DIRECTORY, full_path, flags, channel, attr);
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

static void do_help(const char* const* arguments, size_t count) {
  (void)arguments;
  (void)count;
  console_print(
      "ls [path...]    list directories\n"
      "cat path...     show files\n"
      "cd [directory]  change the current directory\n"
      "pwd             show the current directory\n"
      "help            show this\n"
      "Anything else runs a program from /bin, or from any path with a slash.\n"
      "Ctrl-C stops a program or command. Ctrl-U clears the line.\n");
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
      status = fsd_client_open(PROGRAM_SLOT_DIRECTORY, path, 0, &file, &attr);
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
  uint32_t current;
  if (attr.type != FSD_NODE_FILE) {
    fsd_client_close(file);
    problem = "is a directory";
  } else if (fsd_client_open(PROGRAM_SLOT_DIRECTORY, directory,
                             FSD_OPEN_DIRECTORY | FSD_OPEN_NEW_CLIENT, &current,
                             NULL) != FSD_SUCCESS) {
    fsd_client_close(file);
    problem = "cannot open the current directory";
  } else {
    problem = run(file, attr.size, current, arguments, count, &exit_status);
  }
  if (problem != NULL) {
    complain(name, problem);
  } else if (exit_status != 0) {
    char text[TEXT_STATUS_SIZE];
    text_exit_status(exit_status, text);
    complain(name, text);
  }
}

void commands_init(void) {
  struct fsd_attr attr;
  has_filesystem =
      fsd_client_stat(PROGRAM_SLOT_DIRECTORY, &attr) == FSD_SUCCESS;
}

const char* commands_directory(void) {
  return directory;
}

void commands_run(const char* const* arguments, size_t count) {
  static const struct {
    const char* name;
    void (*run)(const char* const* arguments, size_t count);
  } commands[] = {
      {"cat", do_cat}, {"cd", do_cd},   {"help", do_help},
      {"ls", do_ls},   {"pwd", do_pwd},
  };

  for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
    if (strcmp(arguments[0], commands[i].name) == 0) {
      commands[i].run(arguments, count);
      return;
    }
  }
  run_program(arguments, count);
}
