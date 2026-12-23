/* Run with:
 * cc -std=gnu11 -Wall -Wextra -fsanitize=undefined -fsanitize-undefined-trap-on-error -Iuserspace/programs/shell tests/shell/text_test.c userspace/programs/shell/text.c -o /tmp/text_test && /tmp/text_test
 */
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "text.h"

#define MAX 4

// Compare the arguments, each followed by a bar.
static void splits(const char* text, const char* expected) {
  char* line = strdup(text);
  const char* arguments[MAX];
  size_t count;
  char joined[256] = "";
  assert(text_split(line, arguments, MAX, &count) == NULL);
  for (size_t i = 0; i < count; ++i) {
    strcat(strcat(joined, arguments[i]), "|");
  }
  if (strcmp(joined, expected) != 0) {
    printf("%s: got %s, not %s\n", text, joined, expected);
    abort();
  }
  free(line);
}

static void fails(const char* text) {
  char* line = strdup(text);
  const char* arguments[MAX];
  size_t count;
  assert(text_split(line, arguments, MAX, &count) != NULL);
  free(line);
}

static void resolves(const char* directory, const char* path,
                     const char* expected) {
  size_t size = strlen(directory) + strlen(path) + 2;
  char* result = malloc(size);
  assert(text_resolve(directory, path, result, size) == 0);
  if (strcmp(result, expected) != 0) {
    printf("%s in %s: got %s\n", path, directory, result);
    abort();
  }
  free(result);
}

int main(void) {
  splits("", "");
  splits("  \t ", "");
  splits("a", "a|");
  splits("  one two\tthree  ", "one|two|three|");
  splits("a b c d", "a|b|c|d|");
  splits("a b c d ", "a|b|c|d|");
  splits("\"a b\" 'c  d'", "a b|c  d|");
  splits("a\"b c\"d", "ab cd|");
  splits("'' \"\" x", "||x|");
  splits("a\\ b \\\"c\\\" '\\'", "a b|\"c\"|\\|");
  splits("\"a\\\"b'\"", "a\"b'|");
  fails("a b c d e");
  fails("\"a");
  fails("a 'b");
  fails("a\\");

  resolves("/", "", "/");
  resolves("/", ".", "/");
  resolves("/", "..", "/");
  resolves("/", "a", "/a");
  resolves("/a", "b", "/a/b");
  resolves("/a/b", "..", "/a");
  resolves("/a/b", "../..", "/");
  resolves("/a/b", "../../../c", "/c");
  resolves("/a/b", "/c//d/./e/", "/c/d/e");
  resolves("/a", "..b/...", "/a/..b/...");
  char result[8];
  assert(text_resolve("/", "1234567", result, sizeof(result)) != 0);
  assert(text_resolve("/", "123456", result, sizeof(result)) == 0);
  assert(text_resolve("/1234567", "x", result, sizeof(result)) != 0);
  assert(text_resolve("/123456", "x", result, sizeof(result)) != 0);
  assert(text_resolve("/123456", "..", result, sizeof(result)) == 0);

  static const struct {
    int status;
    const char* text;
  } statuses[] = {{0, "exited with status 0"},
                  {10, "exited with status 10"},
                  {-1, "exited with status -1"},
                  {INT_MAX, "exited with status 2147483647"},
                  {INT_MIN, "exited with status -2147483648"}};
  for (size_t i = 0; i < sizeof(statuses) / sizeof(statuses[0]); ++i) {
    char text[TEXT_STATUS_SIZE];
    text_exit_status(statuses[i].status, text);
    assert(strcmp(text, statuses[i].text) == 0);
  }

  // Any line, in memory of exactly its size.
  srand(1);
  for (int i = 0; i < 200000; ++i) {
    char line[24];
    int length = rand() % 23;
    for (int j = 0; j < length; ++j) {
      line[j] = " \t'\"\\ab/."[rand() % 9];
    }
    line[length] = '\0';
    char* exact = strdup(line);
    const char* arguments[MAX];
    size_t count;
    text_split(exact, arguments, MAX, &count);
    free(exact);
    char path[12];
    if (text_resolve("/a/bc", line, path, sizeof(path)) == 0) {
      assert(path[0] == '/' && strstr(path, "//") == NULL);
    }
  }
  puts("Shell text test passed");
}
