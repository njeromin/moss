#include <services/config.h>

#include <stdlib.h>
#include <string.h>

#define SERVICE_SUFFIX ".service"
#define SERVICE_SUFFIX_LEN (sizeof(SERVICE_SUFFIX) - 1)

static bool is_space(char c) {
  return c == ' ' || c == '\t' || c == '\r';
}

// Take the next word from a line. It is NULL at the end or a comment. Returns
// false if a quote is missing.
static bool next_word(char** line, char** word) {
  char* in = *line;
  while (is_space(*in)) {
    ++in;
  }
  *word = NULL;
  if (*in == '\0' || *in == '#') {
    *line = in;
    return true;
  }
  *word = in;
  char* out = in;
  bool quoted = false;
  for (; *in != '\0' && (quoted || !is_space(*in)); ++in) {
    if (*in == '"') {
      quoted = !quoted;
    } else {
      *out++ = *in;
    }
  }
  // Ending the word may overwrite the space after it.
  *line = *in != '\0' ? in + 1 : in;
  *out = '\0';
  return !quoted;
}

static void report(service_config_error_fn on_error, void* context,
                   unsigned line, const char* problem) {
  if (on_error != NULL) {
    on_error(line, problem, context);
  }
}

static char* copy_string(const char* text) {
  size_t len = strlen(text) + 1;
  char* copy = malloc(len);
  if (copy != NULL) {
    memcpy(copy, text, len);
  }
  return copy;
}

static bool list_push(struct service_string_list* list, const char* value) {
  if (list->count == list->capacity) {
    size_t next_cap = list->capacity == 0 ? 4 : list->capacity * 2;
    if (next_cap < list->capacity || next_cap > SIZE_MAX / sizeof(char*)) {
      return false;
    }
    char** grown = realloc(list->items, next_cap * sizeof(char*));
    if (grown == NULL) {
      return false;
    }
    list->items = grown;
    list->capacity = next_cap;
  }
  char* copy = copy_string(value);
  if (copy == NULL) {
    return false;
  }
  list->items[list->count++] = copy;
  return true;
}

static void list_free(struct service_string_list* list) {
  for (size_t i = 0; i < list->count; ++i) {
    free(list->items[i]);
  }
  free(list->items);
  list->items = NULL;
  list->count = 0;
  list->capacity = 0;
}

bool service_string_list_contains(const struct service_string_list* list,
                                  const char* value) {
  if (list == NULL || value == NULL) {
    return false;
  }
  for (size_t i = 0; i < list->count; ++i) {
    if (strcmp(list->items[i], value) == 0) {
      return true;
    }
  }
  return false;
}

static bool valid_name(const char* name) {
  if (name == NULL || name[0] == '\0' || name[0] == '.') {
    return false;
  }
  for (const char* p = name; *p != '\0'; ++p) {
    if (*p == '/' || is_space(*p)) {
      return false;
    }
  }
  return true;
}

bool service_filename_to_name(const char* filename, char* out,
                              size_t out_size) {
  if (filename == NULL || out == NULL || out_size == 0) {
    return false;
  }
  size_t len = strlen(filename);
  if (len <= SERVICE_SUFFIX_LEN ||
      strcmp(filename + len - SERVICE_SUFFIX_LEN, SERVICE_SUFFIX) != 0) {
    return false;
  }
  size_t stem_len = len - SERVICE_SUFFIX_LEN;
  if (stem_len >= out_size) {
    return false;
  }
  memcpy(out, filename, stem_len);
  out[stem_len] = '\0';
  if (!valid_name(out)) {
    out[0] = '\0';
    return false;
  }
  return true;
}

static bool is_hex(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
         (c >= 'A' && c <= 'F');
}

static bool valid_pci_match(const char* s) {
  if (s == NULL || s[0] == '\0') {
    return false;
  }
  const char* p = s;
  for (;;) {
    for (int i = 0; i < 4; ++i) {
      if (!is_hex(*p++)) {
        return false;
      }
    }
    if (*p++ != ':') {
      return false;
    }
    for (int i = 0; i < 4; ++i) {
      if (!is_hex(*p++)) {
        return false;
      }
    }
    if (*p == '\0') {
      return true;
    }
    if (*p++ != ',') {
      return false;
    }
  }
}

static const char* parse_device(const char* arg, struct service_spec* spec) {
  if (strcmp(arg, "pci") == 0) {
    spec->device_kind = SERVICE_DEVICE_PCI;
    return NULL;
  }
  if (strncmp(arg, "pci:", 4) == 0) {
    if (!valid_pci_match(arg + 4)) {
      return "pci device match must be vvvv:dddd[,vvvv:dddd...]";
    }
    spec->device_kind = SERVICE_DEVICE_PCI;
    spec->device_match = copy_string(arg + 4);
    return spec->device_match != NULL ? NULL : "not enough memory";
  }
  if (strncmp(arg, "dtb:", 4) == 0) {
    if (arg[4] == '\0') {
      return "dtb device needs a compatible string";
    }
    spec->device_kind = SERVICE_DEVICE_DTB;
    spec->device_match = copy_string(arg + 4);
    return spec->device_match != NULL ? NULL : "not enough memory";
  }
  return "device must be pci, pci:vvvv:dddd, or dtb:<compatible>";
}

static bool valid_program(const char* program) {
  if (program == NULL || program[0] == '\0') {
    return false;
  }
  if (program[0] != '/') {
    return valid_name(program);
  }
  if (program[1] == '\0') {
    return false;
  }
  const char* p = program;
  while (*p == '/') {
    const char* part = ++p;
    while (*p != '\0' && *p != '/') {
      ++p;
    }
    size_t len = (size_t)(p - part);
    if (len == 0 || (len == 1 && part[0] == '.') ||
        (len == 2 && part[0] == '.' && part[1] == '.')) {
      return false;
    }
  }
  return true;
}

static bool parse_size(const char* text, size_t* out) {
  if (text == NULL || text[0] == '\0') {
    return false;
  }
  size_t value = 0;
  const char* p = text;
  if (*p < '0' || *p > '9') {
    return false;
  }
  while (*p >= '0' && *p <= '9') {
    size_t digit = (size_t)(*p - '0');
    if (value > (SIZE_MAX - digit) / 10) {
      return false;
    }
    value = value * 10 + digit;
    ++p;
  }
  size_t scale = 1;
  if (*p != '\0') {
    if (p[1] != '\0') {
      return false;
    }
    switch (*p) {
      case 'k':
      case 'K':
        scale = 1024;
        break;
      case 'm':
      case 'M':
        scale = 1024 * 1024;
        break;
      case 'g':
      case 'G':
        scale = 1024ULL * 1024 * 1024;
        break;
      default:
        return false;
    }
  }
  if (value > SIZE_MAX / scale) {
    return false;
  }
  *out = value * scale;
  return true;
}

static const char* parse_name_list(char** line,
                                   struct service_string_list* list,
                                   const char* empty_problem) {
  char* word;
  bool any = false;
  for (;;) {
    if (!next_word(line, &word)) {
      return "missing closing quote";
    }
    if (word == NULL) {
      break;
    }
    if (!valid_name(word)) {
      return "names cannot be empty, start with '.', or contain slashes";
    }
    if (!list_push(list, word)) {
      return "not enough memory";
    }
    any = true;
  }
  return any ? NULL : empty_problem;
}

static const char* parse_directive(struct service_spec* spec, const char* key,
                                   char** line) {
  char* arg = NULL;
  char* extra = NULL;
  if (strcmp(key, "program") == 0) {
    if (!next_word(line, &arg) || !next_word(line, &extra)) {
      return "missing closing quote";
    }
    if (arg == NULL) {
      return "program needs a name or path";
    }
    if (extra != NULL) {
      return "there is something after the end";
    }
    if (spec->program != NULL) {
      return "program is already set";
    }
    if (!valid_program(arg)) {
      return "program must be a name or an absolute path";
    }
    spec->program = copy_string(arg);
    return spec->program != NULL ? NULL : "not enough memory";
  }
  if (strcmp(key, "device") == 0) {
    if (!next_word(line, &arg) || !next_word(line, &extra)) {
      return "missing closing quote";
    }
    if (arg == NULL) {
      return "device needs pci or dtb:<compatible>";
    }
    if (extra != NULL) {
      return "there is something after the end";
    }
    if (spec->device_kind != SERVICE_DEVICE_NONE) {
      return "device is already set";
    }
    return parse_device(arg, spec);
  }
  if (strcmp(key, "internal") == 0) {
    if (!next_word(line, &arg) || !next_word(line, &extra)) {
      return "missing closing quote";
    }
    if (arg == NULL) {
      return "internal needs a kind";
    }
    if (extra != NULL) {
      return "there is something after the end";
    }
    if (spec->internal != SERVICE_INTERNAL_NONE) {
      return "internal is already set";
    }
    if (strcmp(arg, "mounts") == 0) {
      spec->internal = SERVICE_INTERNAL_MOUNTS;
      return NULL;
    }
    return "unknown internal service";
  }
  if (strcmp(key, "args") == 0) {
    bool any = false;
    for (;;) {
      if (!next_word(line, &arg)) {
        return "missing closing quote";
      }
      if (arg == NULL) {
        break;
      }
      if (!list_push(&spec->args, arg)) {
        return "not enough memory";
      }
      any = true;
    }
    return any ? NULL : "args needs at least one argument";
  }
  if (strcmp(key, "for") == 0) {
    if (!next_word(line, &arg) || !next_word(line, &extra)) {
      return "missing closing quote";
    }
    if (arg == NULL) {
      return "for needs a resource name";
    }
    if (extra != NULL) {
      return "there is something after the end";
    }
    if (spec->for_resource != NULL) {
      return "for is already set";
    }
    if (!valid_name(arg)) {
      return "names cannot be empty, start with '.', or contain slashes";
    }
    spec->for_resource = copy_string(arg);
    return spec->for_resource != NULL ? NULL : "not enough memory";
  }
  if (strcmp(key, "after") == 0) {
    return parse_name_list(line, &spec->after, "after needs at least one name");
  }
  if (strcmp(key, "needs") == 0) {
    return parse_name_list(line, &spec->needs,
                           "needs needs at least one resource");
  }
  if (strcmp(key, "provides") == 0) {
    return parse_name_list(line, &spec->provides,
                           "provides needs at least one resource");
  }
  if (strcmp(key, "uses") == 0) {
    return parse_name_list(line, &spec->uses,
                           "uses needs at least one capability");
  }
  if (strcmp(key, "memory") == 0) {
    char* limit_arg = NULL;
    if (!next_word(line, &arg) || !next_word(line, &limit_arg) ||
        !next_word(line, &extra)) {
      return "missing closing quote";
    }
    if (arg == NULL) {
      return "memory needs a size";
    }
    if (extra != NULL) {
      return "there is something after the end";
    }
    size_t reserved = 0;
    if (!parse_size(arg, &reserved)) {
      return "invalid memory size";
    }
    size_t limit = MEMORY_UNLIMITED;
    if (limit_arg != NULL && strcmp(limit_arg, "unlimited") != 0) {
      if (!parse_size(limit_arg, &limit)) {
        return "invalid memory limit";
      }
    }
    if (limit != MEMORY_UNLIMITED && reserved > limit) {
      return "reserved memory is larger than the limit";
    }
    spec->memory_reserved = reserved;
    spec->memory_limit = limit;
    return NULL;
  }
  if (strcmp(key, "restart") == 0) {
    if (!next_word(line, &arg) || !next_word(line, &extra)) {
      return "missing closing quote";
    }
    if (arg == NULL) {
      return "restart needs never or always";
    }
    if (extra != NULL) {
      return "there is something after the end";
    }
    if (strcmp(arg, "never") == 0) {
      spec->restart = SERVICE_RESTART_NEVER;
    } else if (strcmp(arg, "always") == 0) {
      spec->restart = SERVICE_RESTART_ALWAYS;
    } else {
      return "restart must be never or always";
    }
    return NULL;
  }
  if (strcmp(key, "disabled") == 0) {
    if (!next_word(line, &extra)) {
      return "missing closing quote";
    }
    if (extra != NULL) {
      return "there is something after the end";
    }
    spec->disabled = true;
    return NULL;
  }
  return "unknown setting";
}

static const char* validate_spec(const struct service_spec* spec) {
  if (spec->internal != SERVICE_INTERNAL_NONE && spec->program != NULL) {
    return "service cannot have both internal and program";
  }
  if (spec->device_kind != SERVICE_DEVICE_NONE && spec->program == NULL) {
    return "device service needs a program";
  }
  if (!spec->disabled && spec->internal == SERVICE_INTERNAL_NONE &&
      spec->program == NULL) {
    return "service needs a program or internal setting";
  }
  if (spec->internal != SERVICE_INTERNAL_NONE &&
      (spec->device_kind != SERVICE_DEVICE_NONE || spec->args.count != 0 ||
       spec->for_resource != NULL || spec->uses.count != 0 ||
       spec->memory_reserved != 0 || spec->memory_limit != MEMORY_UNLIMITED ||
       spec->restart != SERVICE_RESTART_NEVER)) {
    return "internal service cannot use program settings";
  }
  if (spec->device_kind != SERVICE_DEVICE_NONE &&
      (spec->args.count != 0 || spec->for_resource != NULL ||
       spec->uses.count != 0 || spec->restart != SERVICE_RESTART_NEVER)) {
    return "device service cannot use args, for, uses, or restart";
  }
  return NULL;
}

void service_spec_free(struct service_spec* spec) {
  if (spec == NULL) {
    return;
  }
  free(spec->name);
  free(spec->program);
  free(spec->device_match);
  free(spec->for_resource);
  list_free(&spec->args);
  list_free(&spec->after);
  list_free(&spec->needs);
  list_free(&spec->provides);
  list_free(&spec->uses);
  memset(spec, 0, sizeof(*spec));
}

bool service_spec_parse(const char* name, char* text, struct service_spec* spec,
                        service_config_error_fn on_error, void* context) {
  memset(spec, 0, sizeof(*spec));
  spec->memory_limit = MEMORY_UNLIMITED;
  if (!valid_name(name)) {
    report(on_error, context, 0, "invalid service name");
    return false;
  }
  spec->name = copy_string(name);
  if (spec->name == NULL) {
    report(on_error, context, 0, "not enough memory");
    return false;
  }

  unsigned line_number = 0;
  bool ok = true;
  char* cursor = text;
  while (*cursor != '\0') {
    char* line = cursor;
    char* end = line;
    while (*end != '\0' && *end != '\n') {
      ++end;
    }
    cursor = *end != '\0' ? end + 1 : end;
    *end = '\0';
    ++line_number;

    char* key = NULL;
    if (!next_word(&line, &key)) {
      report(on_error, context, line_number, "missing closing quote");
      ok = false;
      continue;
    }
    if (key == NULL) {
      continue;
    }
    const char* problem = parse_directive(spec, key, &line);
    if (problem != NULL) {
      report(on_error, context, line_number, problem);
      ok = false;
    }
  }

  if (ok) {
    const char* check = validate_spec(spec);
    if (check != NULL) {
      report(on_error, context, 0, check);
      ok = false;
    }
  }
  if (!ok) {
    service_spec_free(spec);
  }
  return ok;
}
