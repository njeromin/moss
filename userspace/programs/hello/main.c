#include <stddef.h>
#include <string.h>
#include <syscall.h>
#include <program/console.h>
#include <serial/client.h>

// Example of a program for the shell, which greets whoever its arguments name.

static void print(const char* text) {
  serial_write(PROGRAM_SLOT_CONSOLE, text, strlen(text));
}

int main(void) {
  const char* arguments[PROGRAM_MAX_ARGUMENTS];
  size_t count;
  if (program_get_arguments(arguments, &count) != SYS_OK) {
    return 1;
  }
  print("Hello");
  for (size_t i = 1; i < count; ++i) {
    print(i == 1 ? ", " : " ");
    print(arguments[i]);
  }
  print("!\n");
  return 0;
}
