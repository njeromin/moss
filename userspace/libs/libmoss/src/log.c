#include <log.h>

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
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

static void put_unsigned(struct line* line, uint64_t value, unsigned base,
                         size_t width) {
  char digits[24];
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

enum int_length {
  LENGTH_INT,
  LENGTH_LONG,
  LENGTH_LLONG,
  LENGTH_SIZE,
};

static uint64_t next_unsigned(va_list* args, enum int_length length) {
  switch (length) {
    case LENGTH_LONG:
      return va_arg(*args, unsigned long);
    case LENGTH_LLONG:
      return va_arg(*args, unsigned long long);
    case LENGTH_SIZE:
      return va_arg(*args, size_t);
    default:
      return va_arg(*args, unsigned);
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
    if (*format == '0') {
      ++format;
      while (*format >= '0' && *format <= '9') {
        width = width * 10 + (size_t)(*format - '0');
        ++format;
      }
    }
    enum int_length length = LENGTH_INT;
    if (*format == 'l') {
      ++format;
      if (*format == 'l') {
        length = LENGTH_LLONG;
        ++format;
      } else {
        length = LENGTH_LONG;
      }
    } else if (*format == 'z') {
      length = LENGTH_SIZE;
      ++format;
    }
    if (*format == 's' && length == LENGTH_INT) {
      for (const char* s = va_arg(args, const char*); *s != '\0'; ++s) {
        put(&line, *s);
      }
    } else if (*format == 'u') {
      put_unsigned(&line, next_unsigned(&args, length), 10, width);
    } else if (*format == 'x') {
      put_unsigned(&line, next_unsigned(&args, length), 16, width);
    } else if (*format == '%' && length == LENGTH_INT) {
      put(&line, '%');
    } else {
      break;
    }
  }
  va_end(args);
  sys_debug_log(line.text, line.length);
}
