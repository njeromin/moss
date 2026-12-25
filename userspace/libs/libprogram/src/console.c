#include <program/console.h>

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <syscall.h>

// The first message starts with this. After it come the arguments, the current
// directory and the paths of the entries, each with its terminating null byte.
// The entries' channels are sent with it, in the same order. If service_count is
// non-zero, follow-up messages carry chunks of named service capabilities (each
// name terminated by a null byte, in the same order as the message's caps).
struct startup_header {
  uint32_t argument_count;
  uint32_t entry_count;
  uint32_t service_count;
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

static void close_services_from(const struct program_startup* startup,
                                size_t from) {
  for (size_t i = from; i < startup->service_count; ++i) {
    if (startup->services[i].channel != CAP_SLOT_NULL) {
      sys_cap_delete(startup->services[i].channel);
    }
  }
}

void program_close_entries(const struct program_startup* startup) {
  for (size_t i = 0; i < startup->entry_count; ++i) {
    sys_cap_delete(startup->entries[i].channel);
  }
  close_services_from(startup, 0);
}

static bool validate_services(const struct program_startup* startup) {
  if (startup->service_count > 0 && startup->services == NULL) {
    return false;
  }
  if (startup->service_count > UINT32_MAX) {
    return false;
  }
  for (size_t i = 0; i < startup->service_count; ++i) {
    const char* name = startup->services[i].name;
    if (name == NULL || name[0] == '\0' ||
        strlen(name) + 1 > CHANNEL_MAX_MESSAGE_BYTES) {
      return false;
    }
  }
  return true;
}

// Sends all startup messages and takes ownership of the entries' and services'
// channels, closing any that were not sent if an error occurs.
static int send_startup(uint32_t channel,
                        const struct program_startup* startup) {
  if (startup->argument_count > PROGRAM_MAX_ARGUMENTS ||
      startup->entry_count > PROGRAM_MAX_ENTRIES ||
      !validate_services(startup)) {
    program_close_entries(startup);
    return SYS_ERR_INVALID_ARG;
  }
  const struct startup_header header = {
      .argument_count = (uint32_t)startup->argument_count,
      .entry_count = (uint32_t)startup->entry_count,
      .service_count = (uint32_t)startup->service_count,
  };
  struct startup_message message;
  memcpy(message.data, &header, sizeof(header));
  message.size = sizeof(header);
  for (size_t i = 0; i < startup->argument_count; ++i) {
    if (startup->arguments[i] == NULL ||
        !add_text(&message, startup->arguments[i])) {
      program_close_entries(startup);
      return SYS_ERR_INVALID_ARG;
    }
  }
  if (startup->directory == NULL || startup->directory[0] != '/' ||
      !add_text(&message, startup->directory)) {
    program_close_entries(startup);
    return SYS_ERR_INVALID_ARG;
  }
  uint32_t channels[PROGRAM_MAX_ENTRIES];
  for (size_t i = 0; i < startup->entry_count; ++i) {
    const struct namespace_entry* entry = &startup->entries[i];
    if (entry->path == NULL || entry->path[0] != '/' ||
        !add_text(&message, entry->path)) {
      program_close_entries(startup);
      return SYS_ERR_INVALID_ARG;
    }
    channels[i] = entry->channel;
  }
  int err = sys_channel_write(channel, message.data, message.size, channels,
                              startup->entry_count);
  if (err != SYS_OK) {
    program_close_entries(startup);
    return err;
  }

  // Send named services in chunks fitting both byte and capability limits.
  size_t index = 0;
  while (index < startup->service_count) {
    message.size = 0;
    uint32_t chunk_caps[CHANNEL_MAX_MESSAGE_CAPS];
    size_t chunk_count = 0;
    while (index + chunk_count < startup->service_count &&
           chunk_count < CHANNEL_MAX_MESSAGE_CAPS) {
      const struct program_service* service =
          &startup->services[index + chunk_count];
      if (!add_text(&message, service->name)) {
        break;
      }
      chunk_caps[chunk_count++] = service->channel;
    }
    err = sys_channel_write(channel, message.data, message.size, chunk_caps,
                            chunk_count);
    if (err != SYS_OK) {
      close_services_from(startup, index);
      return err;
    }
    index += chunk_count;
  }
  return SYS_OK;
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
    if (console != CAP_SLOT_NULL) {
      sys_cap_delete(console);
    }
    if (rng != CAP_SLOT_NULL) {
      sys_cap_delete(rng);
    }
    program_close_entries(startup);
    return err;
  }
  err = send_startup(end, startup);
  // Give all of them, whether or not something has failed.
  int results[] = {
      program_give(program, program_end, PROGRAM_SLOT_STARTUP),
      console != CAP_SLOT_NULL
          ? program_give(program, console, PROGRAM_SLOT_CONSOLE)
          : SYS_OK,
      clock != CAP_SLOT_NULL
          ? sys_cap_copy(clock, program->cnode, PROGRAM_SLOT_CLOCK,
                         CAP_RIGHT_READ, NULL)
          : SYS_OK,
      rng != CAP_SLOT_NULL ? program_give(program, rng, PROGRAM_SLOT_RNG)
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
                          struct program_startup* startup,
                          uint32_t* service_count) {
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
  startup->service_count = 0;
  startup->services = NULL;
  *service_count = header.service_count;
  return at == size;
}

static int receive_services(size_t count, struct program_service** out_services,
                            char** out_names) {
  if (count > SIZE_MAX / sizeof(struct program_service) ||
      count > SIZE_MAX / sizeof(size_t)) {
    return SYS_ERR_INVALID_ARG;
  }
  struct program_service* services =
      calloc(count, sizeof(struct program_service));
  size_t* name_offsets = calloc(count, sizeof(size_t));
  if (services == NULL || name_offsets == NULL) {
    free(services);
    free(name_offsets);
    return SYS_ERR_NO_MEM;
  }

  char* names = NULL;
  size_t names_size = 0;
  size_t names_cap = 0;
  size_t received = 0;
  int err = SYS_OK;
  static char chunk[CHANNEL_MAX_MESSAGE_BYTES];

  while (received < count) {
    uint32_t caps[CHANNEL_MAX_MESSAGE_CAPS];
    size_t chunk_size = 0;
    size_t cap_count = 0;
    err = sys_channel_read(PROGRAM_SLOT_STARTUP, chunk, sizeof(chunk),
                           &chunk_size, caps, CHANNEL_MAX_MESSAGE_CAPS,
                           &cap_count);
    if (err != SYS_OK) {
      break;
    }
    if (cap_count == 0 || cap_count > count - received || chunk_size == 0 ||
        chunk[chunk_size - 1] != '\0') {
      for (size_t i = 0; i < cap_count; ++i) {
        sys_cap_delete(caps[i]);
      }
      err = SYS_ERR_INVALID_ARG;
      break;
    }
    size_t at = 0;
    bool valid = true;
    for (size_t i = 0; i < cap_count; ++i) {
      const char* name = next_text(chunk, chunk_size, &at);
      if (name == NULL || name[0] == '\0') {
        valid = false;
        break;
      }
    }
    if (!valid || at != chunk_size) {
      for (size_t i = 0; i < cap_count; ++i) {
        sys_cap_delete(caps[i]);
      }
      err = SYS_ERR_INVALID_ARG;
      break;
    }
    if (chunk_size > SIZE_MAX - names_size) {
      for (size_t i = 0; i < cap_count; ++i) {
        sys_cap_delete(caps[i]);
      }
      err = SYS_ERR_NO_MEM;
      break;
    }
    size_t needed = names_size + chunk_size;
    if (needed > names_cap) {
      size_t next_cap = names_cap == 0 ? 128 : names_cap;
      while (next_cap < needed) {
        if (next_cap > SIZE_MAX / 2) {
          next_cap = needed;
          break;
        }
        next_cap *= 2;
      }
      char* grown = realloc(names, next_cap);
      if (grown == NULL) {
        for (size_t i = 0; i < cap_count; ++i) {
          sys_cap_delete(caps[i]);
        }
        err = SYS_ERR_NO_MEM;
        break;
      }
      names = grown;
      names_cap = next_cap;
    }
    size_t base = names_size;
    memcpy(names + base, chunk, chunk_size);
    names_size += chunk_size;

    at = 0;
    for (size_t i = 0; i < cap_count; ++i) {
      name_offsets[received] = base + at;
      services[received].channel = caps[i];
      next_text(chunk, chunk_size, &at);
      ++received;
    }
  }

  if (err != SYS_OK) {
    for (size_t i = 0; i < received; ++i) {
      sys_cap_delete(services[i].channel);
    }
    free(services);
    free(name_offsets);
    free(names);
    return err;
  }

  for (size_t i = 0; i < count; ++i) {
    services[i].name = names + name_offsets[i];
  }
  free(name_offsets);
  *out_services = services;
  *out_names = names;
  return SYS_OK;
}

int program_get_startup(struct program_startup* startup) {
  static char message[CHANNEL_MAX_MESSAGE_BYTES];
  static struct program_service* stored_services;
  static char* stored_names;
  uint32_t channels[PROGRAM_MAX_ENTRIES];
  size_t size;
  size_t channel_count;
  int err = sys_channel_read(PROGRAM_SLOT_STARTUP, message, sizeof(message),
                             &size, channels, PROGRAM_MAX_ENTRIES,
                             &channel_count);
  if (err != SYS_OK) {
    return err;
  }
  uint32_t service_count = 0;
  if (!parse_startup(message, size, channels, channel_count, startup,
                     &service_count)) {
    for (size_t i = 0; i < channel_count; ++i) {
      sys_cap_delete(channels[i]);
    }
    return SYS_ERR_INVALID_ARG;
  }
  if (stored_services != NULL) {
    free(stored_services);
    stored_services = NULL;
  }
  if (stored_names != NULL) {
    free(stored_names);
    stored_names = NULL;
  }
  if (service_count > 0) {
    err = receive_services(service_count, &stored_services, &stored_names);
    if (err != SYS_OK) {
      for (size_t i = 0; i < channel_count; ++i) {
        sys_cap_delete(channels[i]);
      }
      startup->entry_count = 0;
      return err;
    }
    startup->service_count = service_count;
    startup->services = stored_services;
  }
  return SYS_OK;
}

uint32_t program_startup_service(const struct program_startup* startup,
                                 const char* name) {
  if (startup == NULL || name == NULL) {
    return CAP_SLOT_NULL;
  }
  for (size_t i = 0; i < startup->service_count; ++i) {
    if (strcmp(startup->services[i].name, name) == 0) {
      return startup->services[i].channel;
    }
  }
  return CAP_SLOT_NULL;
}

uint32_t program_startup_provided(const struct program_startup* startup,
                                  const char* name) {
  if (startup == NULL || name == NULL) {
    return CAP_SLOT_NULL;
  }
  const size_t prefix_len = sizeof(PROGRAM_PROVIDE_PREFIX) - 1;
  for (size_t i = 0; i < startup->service_count; ++i) {
    const char* entry_name = startup->services[i].name;
    if (strncmp(entry_name, PROGRAM_PROVIDE_PREFIX, prefix_len) == 0 &&
        strcmp(entry_name + prefix_len, name) == 0) {
      return startup->services[i].channel;
    }
  }
  return CAP_SLOT_NULL;
}
