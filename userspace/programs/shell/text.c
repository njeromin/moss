#include "text.h"

#include <stdbool.h>
#include <string.h>

const char* text_split(char* line, const char** arguments, size_t max,
                       size_t* count) {
  char* out = line;
  *count = 0;
  for (;;) {
    while (*line == ' ' || *line == '\t') {
      ++line;
    }
    if (*line == '\0') {
      return NULL;
    }
    if (*count == max) {
      return "too many arguments";
    }
    arguments[(*count)++] = out;
    char quote = '\0';
    while (*line != '\0' &&
           (quote != '\0' || (*line != ' ' && *line != '\t'))) {
      char c = *line++;
      if (quote == '\0' && (c == '"' || c == '\'')) {
        quote = c;
      } else if (quote != '\0' && c == quote) {
        quote = '\0';
      } else if (c == '\\' && quote != '\'') {
        if (*line == '\0') {
          return "nothing after the backslash";
        }
        *out++ = *line++;
      } else {
        *out++ = c;
      }
    }
    if (quote != '\0') {
      return "missing closing quote";
    }
    // This may overwrite the space which was just read.
    bool more = *line != '\0';
    if (more) {
      ++line;
    }
    *out++ = '\0';
    if (!more) {
      return NULL;
    }
  }
}

int text_resolve(const char* directory, const char* path, char* result,
                 size_t size) {
  size_t length = 0;
  if (path[0] != '/') {
    length = strlen(directory);
    if (length >= size) {
      return -1;
    }
    memcpy(result, directory, length);
    if (length == 1) {
      length = 0;  // Leave the slash of the root to the next component.
    }
  }
  while (*path != '\0') {
    while (*path == '/') {
      ++path;
    }
    size_t part = 0;
    while (path[part] != '\0' && path[part] != '/') {
      ++part;
    }
    if (part == 2 && path[0] == '.' && path[1] == '.') {
      while (length != 0 && result[--length] != '/') {}
    } else if (part != 0 && !(part == 1 && path[0] == '.')) {
      if (part + 2 > size - length) {
        return -1;
      }
      result[length++] = '/';
      memcpy(result + length, path, part);
      length += part;
    }
    path += part;
  }
  if (length == 0) {
    if (size < 2) {
      return -1;
    }
    result[length++] = '/';
  }
  result[length] = '\0';
  return 0;
}

void text_exit_status(int status, char result[TEXT_STATUS_SIZE]) {
  strlcpy(result, "exited with status ", TEXT_STATUS_SIZE);
  char digits[12];
  size_t at = sizeof(digits) - 1;
  digits[at] = '\0';
  // Unsigned, as the lowest number has no positive counterpart.
  unsigned rest = status < 0 ? 0u - (unsigned)status : (unsigned)status;
  do {
    digits[--at] = (char)('0' + rest % 10);
    rest /= 10;
  } while (rest != 0);
  if (status < 0) {
    digits[--at] = '-';
  }
  strlcpy(result + strlen(result), &digits[at],
          TEXT_STATUS_SIZE - strlen(result));
}
