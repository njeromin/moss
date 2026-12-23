/* Host test of the reader for namespace files. Run from the repository root:
 cc -std=gnu11 -g -O1 -Wall -Wextra -Werror \
 -fsanitize=undefined -fsanitize-undefined-trap-on-error \
 -Iuserspace/libs/libnamespace/include -Iuserspace/libs/libfsd/include \
 tests/namespace/config_test.c userspace/libs/libnamespace/src/config.c \
 -o /tmp/config_test && /tmp/config_test
 */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <namespace/config.h>

#define UUID "01234567-89ab-cdef-0123-456789ABCDEF"

static struct namespace_config config;
static struct namespace_rule rule;
static const char* problem;
static char* text;

// Exactly as large as needed, so that tools notice reading past the end.
static void start(const char* content) {
  free(text);
  text = strdup(content);
  config = (struct namespace_config){.text = text};
}

static void expect_label(unsigned line, const char* path, const char* label) {
  assert(namespace_config_next(&config, &rule, &problem));
  assert(problem == NULL && config.line == line);
  assert(strcmp(rule.path, path) == 0 && rule.source == NAMESPACE_LABEL);
  assert(strcmp(rule.label, label) == 0);
}

static void expect_end(void) {
  assert(!namespace_config_next(&config, &rule, &problem));
}

static void expect_problem(const char* line, const char* expected) {
  start(line);
  assert(namespace_config_next(&config, &rule, &problem));
  if (problem == NULL || strstr(problem, expected) == NULL) {
    printf("%s: %s\n", line, problem != NULL ? problem : "no problem");
    exit(1);
  }
  expect_end();
}

static void expect_root(const char* arguments, const char* expected) {
  char* copy = strdup(arguments);
  size_t length = 0;
  const char* found = namespace_root_argument(copy, &length);
  assert((found == NULL) == (expected == NULL));
  if (found != NULL) {
    assert(length == strlen(expected) && memcmp(found, expected, length) == 0);
  }
  free(copy);
}

int main(void) {
  expect_root("", NULL);
  expect_root("  quiet noroot=label:a \"x root=label:b\"", NULL);
  expect_root("root=label:a", "label:a");
  expect_root(" quiet root=uuid:1  verbose", "uuid:1");
  expect_root("root=label:a root=label:b", "label:b");
  expect_root("root=label:\"a b\" c", "label:\"a b\"");
  expect_root("root=\"label:a", "\"label:a");
  expect_root("root=", "");

  start("");
  expect_end();
  start("\n  \n# only a comment");
  expect_end();

  start("# first\n\n/  label:moss\n\t/home\tlabel:home # why\r\n"
        "\"/mnt/my usb\" label:\"my disk\"\n/a#b label:c#d");
  expect_label(3, "/", "moss");
  const char* first = rule.path;
  expect_label(4, "/home", "home");
  expect_label(5, "/mnt/my usb", "my disk");
  expect_label(6, "/a#b", "c#d");
  expect_end();
  assert(strcmp(first, "/") == 0);  // Earlier rules stay.

  start("/x uuid:" UUID);
  assert(namespace_config_next(&config, &rule, &problem) && problem == NULL);
  static const uint8_t uuid[] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xab,
                                 0xcd, 0xef, 0x01, 0x23, 0x45, 0x67,
                                 0x89, 0xab, 0xcd, 0xef};
  assert(rule.source == NAMESPACE_UUID);
  assert(memcmp(rule.uuid, uuid, sizeof(uuid)) == 0);

  const char* const paths[] = {"home", "/home/", "//", "/a//b", "/..", "/a/../b",
                               "/.", "/a/.", "\"\""};
  for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
    char line[64];
    snprintf(line, sizeof(line), "%s label:a", paths[i]);
    expect_problem(line, "path has to be absolute");
  }
  start("/..a label:a\n/.a/b label:b");
  expect_label(1, "/..a", "a");
  expect_label(2, "/.a/b", "b");

  expect_problem("/a", "does not say");
  expect_problem("/a # label:b", "does not say");
  expect_problem("/a label:", "empty");
  expect_problem("/a label:b c", "after the end");
  expect_problem("/a disk1", "label: or uuid:");
  expect_problem("/a \"label:b", "quote");
  expect_problem("\"/a label:b", "quote");
  expect_problem("/a uuid:", "UUID");
  expect_problem("/a uuid:0123", "UUID");
  expect_problem("/a uuid:" UUID "0", "UUID");
  expect_problem("/a uuid:0123456789abcdef0123456789abcdef", "UUID");
  expect_problem("/a uuid:g1234567-89ab-cdef-0123-456789abcdef", "UUID");
  expect_problem("/a uuid:00000000-0000-0000-0000-000000000000", "UUID");

  // Names which are too long.
  char* line = malloc(3000);
  memset(line, 'a', 2999);
  line[0] = '/';
  strcpy(line + 256, " label:a");
  start(line);
  assert(namespace_config_next(&config, &rule, &problem) && problem == NULL);
  memset(line + 256, 'a', 20);
  strcpy(line + 257, " label:a");
  expect_problem(line, "path has to be");
  free(line);

  // A mistake does not affect the lines after it.
  start("/a \"label:b\nbad label:c\n/d label:d");
  assert(namespace_config_next(&config, &rule, &problem) && problem != NULL);
  assert(namespace_config_next(&config, &rule, &problem) && problem != NULL);
  expect_label(3, "/d", "d");
  expect_end();
  free(text);
  puts("Namespace file tests passed.");
  return 0;
}
