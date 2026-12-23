#include <namespace/config.h>

#include <stddef.h>
#include <string.h>

static bool is_space(char c) {
  return c == ' ' || c == '\t' || c == '\r';
}

// Take the next word from a line. It is NULL at the end or a comment. Returns false if
// a quote is missing.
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

static bool path_valid(const char* path) {
  if (path[0] != '/' || strlen(path) >= FSD_MAX_PATH_LEN) {
    return false;
  }
  if (path[1] == '\0') {
    return true;
  }
  while (*path == '/') {
    const char* name = ++path;
    while (*path != '\0' && *path != '/') {
      ++path;
    }
    size_t length = (size_t)(path - name);
    if (length == 0 || length >= FSD_MAX_NAME_LEN ||
        (length <= 2 && memcmp(name, "..", length) == 0)) {
      return false;
    }
  }
  return true;
}

static int digit_value(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  return c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static bool parse_uuid(const char* text, uint8_t uuid[FSD_UUID_LEN]) {
  bool any = false;
  for (size_t i = 0; i < FSD_UUID_LEN; ++i) {
    if ((i == 4 || i == 6 || i == 8 || i == 10) && *text++ != '-') {
      return false;
    }
    int high = digit_value(text[0]);
    int low = high >= 0 ? digit_value(text[1]) : -1;
    if (low < 0) {
      return false;
    }
    uuid[i] = (uint8_t)(high * 16 + low);
    any = any || uuid[i] != 0;
    text += 2;
  }
  // Zero stands for not having one.
  return any && *text == '\0';
}

static const char* parse_source(const char* text, struct namespace_rule* rule) {
  if (strncmp(text, "label:", 6) == 0) {
    rule->source = NAMESPACE_LABEL;
    rule->label = text + 6;
    return *rule->label != '\0' ? NULL : "the label is empty";
  }
  if (strncmp(text, "uuid:", 5) == 0) {
    rule->source = NAMESPACE_UUID;
    return parse_uuid(text + 5, rule->uuid) ? NULL : "this is not a UUID";
  }
  return "the path has to be followed by label: or uuid:";
}

bool namespace_config_next(struct namespace_config* config,
                           struct namespace_rule* rule, const char** problem) {
  while (*config->text != '\0') {
    char* line = config->text;
    char* end = line;
    while (*end != '\0' && *end != '\n') {
      ++end;
    }
    config->text = *end != '\0' ? end + 1 : end;
    *end = '\0';
    ++config->line;

    char* path;
    char* source = NULL;
    char* extra = NULL;
    bool closed = next_word(&line, &path);
    if (closed && path == NULL) {
      continue;
    }
    closed = closed && next_word(&line, &source) && next_word(&line, &extra);
    memset(rule, 0, sizeof(*rule));
    rule->path = path;
    if (!closed) {
      *problem = "missing closing quote";
    } else if (!path_valid(path)) {
      *problem =
          "the path has to be absolute, without \"..\" or a slash at the end";
    } else if (source == NULL) {
      *problem = "it does not say what is there";
    } else if (extra != NULL) {
      *problem = "there is something after the end";
    } else {
      *problem = parse_source(source, rule);
    }
    return true;
  }
  return false;
}

const char* namespace_root_argument(const char* arguments, size_t* length) {
  const char* found = NULL;
  while (*arguments != '\0') {
    const char* start = arguments;
    bool quoted = false;
    while (*arguments != '\0' && (quoted || !is_space(*arguments))) {
      quoted = quoted != (*arguments++ == '"');
    }
    if (strncmp(start, "root=", 5) == 0) {
      found = start + 5;
      *length = (size_t)(arguments - found);
    }
    while (is_space(*arguments)) {
      ++arguments;
    }
  }
  return found;
}
