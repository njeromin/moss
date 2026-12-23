#include <log.h>

#include <stdarg.h>
#include <stddef.h>
#include <syscall.h>

struct line {
  char text[DEBUG_LOG_MAX_BYTES];
  size_t length;
};

static void put(struct line* line, char c) {
  if (line->length < sizeof(line->text)) {
    line->text[line->length++] = c;
  }
}

static void put_unsigned(struct line* line, unsigned value, unsigned base,
                         size_t width) {
  char digits[sizeof(value) * 8];
  size_t count = 0;
  do {
    digits[count++] = "0123456789abcdef"[value % base];
    value /= base;
  } while (value != 0);
  for (size_t i = count; i < width; ++i) {
    put(line, '0');
  }
  while (count != 0) {
    put(line, digits[--count]);
  }
}

void log_line(const char* format, ...) {
  struct line line;
  line.length = 0;
  va_list args;
  va_start(args, format);
  for (; *format != '\0'; ++format) {
    if (*format != '%') {
      put(&line, *format);
      continue;
    }
    ++format;
    size_t width = 0;
    if (format[0] == '0' && format[1] >= '1' && format[1] <= '9') {
      width = (size_t)(format[1] - '0');
      format += 2;
    }
    if (*format == 's') {
      for (const char* s = va_arg(args, const char*); *s != '\0'; ++s) {
        put(&line, *s);
      }
    } else if (*format == 'u') {
      put_unsigned(&line, va_arg(args, unsigned), 10, width);
    } else if (*format == 'x') {
      put_unsigned(&line, va_arg(args, unsigned), 16, width);
    } else if (*format == '%') {
      put(&line, '%');
    } else {
      break;
    }
  }
  va_end(args);
  sys_debug_log(line.text, line.length);
}
