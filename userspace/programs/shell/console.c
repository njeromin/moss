#include "console.h"

#include <stdint.h>
#include <string.h>
#include <syscall.h>
#include <program/console.h>
#include <serial/client.h>

#define TYPED_SIZE 4096

// Keys which have been read from the channel, but not used yet.
static char typed[TYPED_SIZE];
static size_t typed_first;
static size_t typed_count;

static bool line_started;

// Read one message. Keys which do not fit are lost, except for Ctrl-C.
static int receive(uint64_t timeout_ns, bool* interrupted) {
  char data[SERIAL_MAX_INPUT];
  size_t size;
  int err = serial_read(PROGRAM_SLOT_CONSOLE, data, timeout_ns, &size);
  if (err != SYS_OK) {
    return err;
  }
  for (size_t i = 0; i < size; ++i) {
    if (interrupted != NULL && data[i] == KEY_INTERRUPT) {
      *interrupted = true;
      typed_count = 0;
    } else if (typed_count < TYPED_SIZE) {
      typed[(typed_first + typed_count++) % TYPED_SIZE] = data[i];
    }
  }
  return SYS_OK;
}

bool console_get_key(char* key) {
  while (typed_count == 0) {
    if (receive(TIMEOUT_FOREVER, NULL) != SYS_OK) {
      return false;
    }
  }
  *key = typed[typed_first];
  typed_first = (typed_first + 1) % TYPED_SIZE;
  --typed_count;
  return true;
}

bool console_interrupted(void) {
  bool interrupted = false;
  int err;
  do {
    err = receive(0, &interrupted);
  } while (err == SYS_OK);
  return interrupted || err != SYS_ERR_TIMED_OUT;
}

void console_write(const void* data, size_t size) {
  const char* text = data;
  char buffer[512];
  size_t used = 0;
  for (size_t i = 0; i < size; ++i) {
    if (used + 2 > sizeof(buffer)) {
      serial_write(PROGRAM_SLOT_CONSOLE, buffer, used);
      used = 0;
    }
    if (text[i] == '\n') {
      buffer[used++] = '\r';
    }
    buffer[used++] = text[i];
  }
  serial_write(PROGRAM_SLOT_CONSOLE, buffer, used);
  if (size != 0) {
    line_started = text[size - 1] != '\n';
  }
}

void console_print(const char* text) {
  console_write(text, strlen(text));
}

void console_print_name(const char* name) {
  char shown[256];
  size_t used = 0;
  for (; *name != '\0'; ++name) {
    unsigned char c = (unsigned char)*name;
    shown[used++] = c < 0x20 || c == 0x7f ? '?' : *name;
    if (used == sizeof(shown)) {
      console_write(shown, used);
      used = 0;
    }
  }
  console_write(shown, used);
}

void console_start_line(void) {
  if (line_started) {
    console_print("\n");
  }
}
