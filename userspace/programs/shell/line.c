#include "line.h"

#include "console.h"

#define KEY_BACKSPACE 0x08
#define KEY_CLEAR 0x15  // Ctrl-U
#define KEY_ESCAPE 0x1b
#define KEY_DELETE 0x7f

// Remove the last character, which has several bytes if it is not ASCII.
static size_t erase(const char* line, size_t length) {
  if (length != 0) {
    do {
      --length;
    } while (length != 0 && ((unsigned char)line[length] & 0xc0) == 0x80);
    console_print("\b \b");
  }
  return length;
}

// Arrow keys and the like send several bytes. Skip those after the first.
static bool skip_escape(void) {
  char key;
  if (!console_get_key(&key)) {
    return false;
  }
  if (key == '[' || key == 'O') {
    do {
      if (!console_get_key(&key)) {
        return false;
      }
    } while (key < 0x40 || key > 0x7e);
  }
  return true;
}

bool line_read(char* line, size_t size) {
  static bool after_return;
  size_t length = 0;
  char key;
  while (console_get_key(&key)) {
    // The enter key sends a carriage return, but pasted text may have both.
    bool ignored = key == '\n' && after_return;
    after_return = key == '\r';
    if (ignored) {
      continue;
    }
    if (key == '\r' || key == '\n') {
      console_print("\n");
      line[length] = '\0';
      return true;
    }
    if (key == KEY_INTERRUPT) {
      console_print("^C\n");
      line[0] = '\0';
      return true;
    }
    if (key == KEY_BACKSPACE || key == KEY_DELETE) {
      length = erase(line, length);
    } else if (key == KEY_CLEAR) {
      while (length != 0) {
        length = erase(line, length);
      }
    } else if (key == KEY_ESCAPE) {
      if (!skip_escape()) {
        return false;
      }
    } else if ((unsigned char)key >= 0x20) {
      if (length + 1 < size) {
        line[length++] = key;
        console_write(&key, 1);
      } else {
        console_print("\a");
      }
    }
  }
  return false;
}
