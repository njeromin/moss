#include <program/console.h>

#include <stdbool.h>
#include <string.h>
#include <syscall.h>

// The message starts with this. After it come the arguments, the current directory and
// the paths of the entries, each with its terminating null byte. The entries' channels are sent with it,
// in the same order.
struct startup_header {
  uint32_t argument_count;
  uint32_t entry_count;
};

struct startup_message {
  size_t size;
  char data[CHANNEL_MAX_MESSAGE_BYTES];
};

static bool add_text(struct startup_message* message, const char* text) {
  size_t length = strlen(text) + 1;
  if (length > sizeof(message->data) - message->size) {
    return false;
  }
  memcpy(message->data + message->size, text, length);
  message->size += length;
  return true;
}

// The caller keeps the entries' channels if this fails.
static int send_startup(uint32_t channel,
                        const struct program_startup* startup) {
  const struct startup_header header = {
      .argument_count = (uint32_t)startup->argument_count,
      .entry_count = (uint32_t)startup->entry_count,
  };
  struct startup_message message;
  memcpy(message.data, &header, sizeof(header));
  message.size = sizeof(header);
  for (size_t i = 0; i < startup->argument_count; ++i) {
    if (!add_text(&message, startup->arguments[i])) {
      return SYS_ERR_INVALID_ARG;
    }
  }
  if (startup->directory[0] != '/' || !add_text(&message, startup->directory)) {
    return SYS_ERR_INVALID_ARG;
  }
  uint32_t channels[PROGRAM_MAX_ENTRIES];
  for (size_t i = 0; i < startup->entry_count; ++i) {
    const struct namespace_entry* entry = &startup->entries[i];
    if (entry->path[0] != '/' || !add_text(&message, entry->path)) {
      return SYS_ERR_INVALID_ARG;
    }
    channels[i] = entry->channel;
  }
  return sys_channel_write(channel, message.data, message.size, channels,
                           startup->entry_count);
}

void program_close_entries(const struct program_startup* startup) {
  for (size_t i = 0; i < startup->entry_count; ++i) {
    sys_cap_delete(startup->entries[i].channel);
  }
}

int program_start_console(const struct program* program, uint32_t console,
                          uint32_t clock, uint32_t rng,
                          const struct program_startup* startup,
                          uint32_t* ended) {
  uint32_t end;
  uint32_t program_end;
  int err =
      sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &end, &program_end);
  if (err != SYS_OK) {
    program_destroy(program);
    sys_cap_delete(console);
    program_close_entries(startup);
    return err;
  }
  err = send_startup(end, startup);
  if (err != SYS_OK) {
    program_close_entries(startup);
  }
  // Give all of them, whether or not something has failed.
  int results[] = {
      program_give(program, program_end, PROGRAM_SLOT_STARTUP),
      program_give(program, console, PROGRAM_SLOT_CONSOLE),
      clock != CAP_SLOT_NULL
          ? sys_cap_copy(clock, program->cnode, PROGRAM_SLOT_CLOCK,
                         CAP_RIGHT_READ, NULL)
          : SYS_OK,
      rng != CAP_SLOT_NULL
          ? sys_cap_copy(rng, program->cnode, PROGRAM_SLOT_RNG,
                         CAP_RIGHT_READ | CAP_RIGHT_WRITE, NULL)
          : SYS_OK,
  };
  for (size_t i = 0; i < sizeof(results) / sizeof(results[0]); ++i) {
    err = err == SYS_OK ? results[i] : err;
  }
  if (err == SYS_OK) {
    err = program_start(program);
  } else {
    program_destroy(program);
  }
  if (err != SYS_OK) {
    sys_cap_delete(end);
    return err;
  }
  *ended = end;
  return SYS_OK;
}

// Get the next text from a message which ends with a null byte, or NULL.
static const char* next_text(const char* message, size_t size, size_t* at) {
  if (*at == size) {
    return NULL;
  }
  const char* text = message + *at;
  *at += strlen(text) + 1;
  return text;
}

static bool parse_startup(const char* message, size_t size,
                          const uint32_t* channels, size_t channel_count,
                          struct program_startup* startup) {
  struct startup_header header;
  if (size < sizeof(header) ||
      (size > sizeof(header) && message[size - 1] != '\0')) {
    return false;
  }
  memcpy(&header, message, sizeof(header));
  if (header.argument_count > PROGRAM_MAX_ARGUMENTS ||
      header.entry_count != channel_count) {
    return false;
  }
  size_t at = sizeof(header);
  for (size_t i = 0; i < header.argument_count; ++i) {
    startup->arguments[i] = next_text(message, size, &at);
    if (startup->arguments[i] == NULL) {
      return false;
    }
  }
  startup->directory = next_text(message, size, &at);
  if (startup->directory == NULL || startup->directory[0] != '/') {
    return false;
  }
  for (size_t i = 0; i < channel_count; ++i) {
    const char* path = next_text(message, size, &at);
    if (path == NULL || path[0] != '/') {
      return false;
    }
    startup->entries[i] =
        (struct namespace_entry){.path = path, .channel = channels[i]};
  }
  startup->argument_count = header.argument_count;
  startup->entry_count = channel_count;
  return at == size;
}

int program_get_startup(struct program_startup* startup) {
  static char message[CHANNEL_MAX_MESSAGE_BYTES];
  uint32_t channels[PROGRAM_MAX_ENTRIES];
  size_t size;
  size_t channel_count;
  int err = sys_channel_read(PROGRAM_SLOT_STARTUP, message, sizeof(message),
                             &size, channels, PROGRAM_MAX_ENTRIES,
                             &channel_count);
  if (err != SYS_OK) {
    return err;
  }
  if (!parse_startup(message, size, channels, channel_count, startup)) {
    for (size_t i = 0; i < channel_count; ++i) {
      sys_cap_delete(channels[i]);
    }
    return SYS_ERR_INVALID_ARG;
  }
  return SYS_OK;
}
