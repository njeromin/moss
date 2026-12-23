#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <syscall.h>
#include <fsd/client.h>
#include <program/console.h>
#include <serial/client.h>

// Program for tests/shell, which does what its first argument says.

static void print(const char* text) {
  serial_write(PROGRAM_SLOT_CONSOLE, text, strlen(text));
}

static void spin(void) {
  for (volatile unsigned i = 0;; ++i) {}
}

// Send back keys until the letter q.
static void echo(void) {
  char keys[SERIAL_MAX_INPUT];
  size_t size;
  print("ready\n");
  while (serial_read(PROGRAM_SLOT_CONSOLE, keys, TIMEOUT_FOREVER, &size) ==
         SYS_OK) {
    serial_write(PROGRAM_SLOT_CONSOLE, keys, size);
    for (size_t i = 0; i < size; ++i) {
      if (keys[i] == 'q') {
        return;
      }
    }
  }
}

static void read_file(void) {
  uint32_t file;
  char data[64];
  size_t size;
  if (fsd_client_open(PROGRAM_SLOT_DIRECTORY, "..", 0, &file, NULL) !=
      FSD_ERR_ACCESS_DENIED) {
    print("can leave its directory\n");
  } else if (fsd_client_open(PROGRAM_SLOT_DIRECTORY, "note", 0, &file, NULL) !=
                 FSD_SUCCESS ||
             fsd_client_read(file, 0, data, sizeof(data), &size) !=
                 FSD_SUCCESS) {
    print("cannot read note\n");
  } else {
    serial_write(PROGRAM_SLOT_CONSOLE, data, size);
  }
}

int main(void) {
  const char* arguments[PROGRAM_MAX_ARGUMENTS];
  size_t count;
  if (program_get_arguments(arguments, &count) != SYS_OK || count < 2) {
    return 1;
  }
  const char* action = arguments[1];
  if (strcmp(action, "arguments") == 0) {
    for (size_t i = 0; i < count; ++i) {
      print("[");
      print(arguments[i]);
      print("]");
    }
  } else if (strcmp(action, "echo") == 0) {
    echo();
  } else if (strcmp(action, "file") == 0) {
    read_file();
  } else if (strcmp(action, "spin") == 0) {
    print("spinning\n");
    spin();
  } else if (strcmp(action, "flood") == 0) {
    for (;;) {
      print("flood ");
    }
  } else if (strcmp(action, "lines") == 0) {
    // More than fits in the channel at once, all sent before ending.
    for (unsigned i = 0; i < 2000; ++i) {
      char line[] = "line 0000\n";
      for (unsigned digit = 0, n = i; digit < 4; ++digit, n /= 10) {
        line[8 - digit] = (char)('0' + n % 10);
      }
      print(line);
    }
  } else if (strcmp(action, "fail") == 0) {
    print("failing");
    return -12;
  } else if (strcmp(action, "crash") == 0) {
    *(volatile unsigned*)16 = 0;
  } else if (strcmp(action, "hide") == 0) {
    // The shell takes this for its end.
    sys_cap_delete(PROGRAM_SLOT_ARGUMENTS);
    spin();
  } else if (strcmp(action, "silent") == 0) {
    sys_cap_delete(PROGRAM_SLOT_CONSOLE);
    spin();
  }
  return 0;
}
