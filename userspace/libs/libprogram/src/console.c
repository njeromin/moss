#include <program/console.h>

#include <string.h>
#include <syscall.h>

// The arguments are sent as one message, each with its terminating null byte.
static int send_arguments(uint32_t channel, const char* const* arguments,
                          size_t count) {
  char message[CHANNEL_MAX_MESSAGE_BYTES];
  size_t size = 0;
  if (count > PROGRAM_MAX_ARGUMENTS) {
    return SYS_ERR_INVALID_ARG;
  }
  for (size_t i = 0; i < count; ++i) {
    size_t length = strlen(arguments[i]) + 1;
    if (length > sizeof(message) - size) {
      return SYS_ERR_INVALID_ARG;
    }
    memcpy(message + size, arguments[i], length);
    size += length;
  }
  return sys_channel_write(channel, message, size, NULL, 0);
}

int program_start_console(const struct program* program, uint32_t console,
                          uint32_t directory, uint32_t clock,
                          const char* const* arguments, size_t count,
                          uint32_t* ended) {
  uint32_t end;
  uint32_t program_end;
  int err =
      sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &end, &program_end);
  if (err != SYS_OK) {
    program_destroy(program);
    sys_cap_delete(console);
    sys_cap_delete(directory);
    return err;
  }
  err = send_arguments(end, arguments, count);
  // Give all of them, whether or not something has failed.
  int results[] = {
      program_give(program, program_end, PROGRAM_SLOT_ARGUMENTS),
      program_give(program, console, PROGRAM_SLOT_CONSOLE),
      directory != CAP_SLOT_NULL
          ? program_give(program, directory, PROGRAM_SLOT_DIRECTORY)
          : SYS_OK,
      clock != CAP_SLOT_NULL
          ? sys_cap_copy(clock, program->cnode, PROGRAM_SLOT_CLOCK,
                         CAP_RIGHT_READ, NULL)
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

int program_get_arguments(const char* arguments[PROGRAM_MAX_ARGUMENTS],
                          size_t* count) {
  static char message[CHANNEL_MAX_MESSAGE_BYTES];
  size_t size;
  size_t cap_count;
  int err = sys_channel_read(PROGRAM_SLOT_ARGUMENTS, message, sizeof(message),
                             &size, NULL, 0, &cap_count);
  if (err != SYS_OK) {
    return err;
  }
  if (size != 0 && message[size - 1] != '\0') {
    return SYS_ERR_INVALID_ARG;
  }
  *count = 0;
  for (size_t at = 0; at < size; at += strlen(message + at) + 1) {
    if (*count == PROGRAM_MAX_ARGUMENTS) {
      return SYS_ERR_INVALID_ARG;
    }
    arguments[(*count)++] = message + at;
  }
  return SYS_OK;
}
