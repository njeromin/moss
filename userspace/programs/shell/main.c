#include <stddef.h>
#include <program/console.h>
#include "commands.h"
#include "console.h"
#include "line.h"
#include "run.h"
#include "text.h"

#define MAX_LINE 1024

// An interactive shell. It is a console program like those it starts.
int main(void) {
  static char line[MAX_LINE];
  run_init();
  static struct program_startup startup;
  if (program_get_startup(&startup) != SYS_OK) {
    startup = (struct program_startup){0};
  }
  commands_init(&startup);
  console_print("\nType help for a list of commands.\n");
  for (;;) {
    console_start_line();
    console_print_name(commands_directory());
    console_print(" $ ");
    if (!line_read(line, sizeof(line))) {
      return 0;
    }
    const char* arguments[PROGRAM_MAX_ARGUMENTS];
    size_t count;
    const char* problem =
        text_split(line, arguments, PROGRAM_MAX_ARGUMENTS, &count);
    if (problem != NULL) {
      console_print(problem);
      console_print("\n");
    } else if (count != 0) {
      commands_run(arguments, count);
    }
  }
}
