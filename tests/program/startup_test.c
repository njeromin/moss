/* Host test of what libprogram sends to a program when it starts. Run from the
 repository root:
 cc -std=gnu11 -g -O1 -Wall -Wextra -Werror \
 -fsanitize=undefined -fsanitize-undefined-trap-on-error \
 -Itests/program/include -Icommon/include -Iuserspace/libs/libprogram/include \
 -Iuserspace/libs/libnamespace/include tests/program/startup_test.c \
 userspace/libs/libprogram/src/console.c -o /tmp/startup_test && /tmp/startup_test
 */
#include <assert.h>
#include <program/console.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <syscall.h>

#define CONSOLE 100
#define CHANNEL 200  // The first of the entries' channels.
#define END 300
#define PROGRAM_END 301
#define SLOTS 400
// Besides the counts, there is the directory, and the null byte of the argument.
#define LONGEST (CHANNEL_MAX_MESSAGE_BYTES - 2 * sizeof(uint32_t) - sizeof("/") - 1)

static bool open[SLOTS];
static struct {
  bool sent;
  char data[CHANNEL_MAX_MESSAGE_BYTES];
  size_t size;
  uint32_t caps[CHANNEL_MAX_MESSAGE_CAPS];
  size_t cap_count;
} message;
static int create_result;
static int write_result;
static int start_result;
static bool destroyed;
static const char* directory = "/";

int sys_cap_copy(uint32_t slot, uint32_t cnode, uint32_t new_slot,
                 uint8_t rights, uint32_t* out) {
  (void)slot, (void)cnode, (void)new_slot, (void)rights, (void)out;
  return SYS_OK;
}

int sys_cap_delete(uint32_t slot) {
  assert(slot < SLOTS && open[slot]);  // Never twice.
  open[slot] = false;
  return SYS_OK;
}

int sys_channel_create(uint32_t flags, uint32_t slot_a, uint32_t slot_b,
                       uint32_t* out_a, uint32_t* out_b) {
  (void)flags, (void)slot_a, (void)slot_b;
  if (create_result == SYS_OK) {
    open[*out_a = END] = true;
    open[*out_b = PROGRAM_END] = true;
  }
  return create_result;
}

// As in the kernel, the sender keeps the capabilities if this fails.
int sys_channel_write(uint32_t slot, const void* data, size_t size,
                      const uint32_t* caps, size_t cap_count) {
  assert(slot == END && size <= CHANNEL_MAX_MESSAGE_BYTES &&
         cap_count <= CHANNEL_MAX_MESSAGE_CAPS);
  if (write_result == SYS_OK) {
    memcpy(message.data, data, size);
    message.size = size;
    for (size_t i = 0; i < cap_count; ++i) {
      assert(open[caps[i]]);
      message.caps[i] = caps[i];
    }
    message.cap_count = cap_count;
    message.sent = true;
  }
  return write_result;
}

int sys_channel_read(uint32_t slot, void* data, size_t max_size, size_t* size,
                     uint32_t* caps, size_t max_caps, size_t* cap_count) {
  assert(slot == PROGRAM_SLOT_STARTUP && max_size >= message.size &&
         max_caps >= message.cap_count);
  if (!message.sent) {
    return SYS_ERR_WOULD_BLOCK;
  }
  message.sent = false;
  memcpy(data, message.data, message.size);
  *size = message.size;
  memcpy(caps, message.caps, message.cap_count * sizeof(caps[0]));
  *cap_count = message.cap_count;
  return SYS_OK;
}

int program_give(const struct program* program, uint32_t slot,
                 uint32_t program_slot) {
  (void)program, (void)program_slot;
  return sys_cap_delete(slot);
}

int program_start(const struct program* program) {
  (void)program;
  return start_result;
}

void program_destroy(const struct program* program) {
  (void)program;
  destroyed = true;
}

static size_t count_open(void) {
  size_t count = 0;
  for (size_t i = 0; i < SLOTS; ++i) {
    count += open[i];
  }
  return count;
}

static void reset(void) {
  memset(open, 0, sizeof(open));
  memset(&message, 0, sizeof(message));
  create_result = write_result = start_result = SYS_OK;
  destroyed = false;
  directory = "/";
}

static int start(struct namespace_entry* entries, size_t entry_count,
                 const char* const* arguments, size_t argument_count) {
  const struct program program = {0};
  struct program_startup startup = {.argument_count = argument_count,
                                    .directory = directory,
                                    .entry_count = entry_count};
  uint32_t ended;
  open[CONSOLE] = true;
  for (size_t i = 0; i < entry_count; ++i) {
    entries[i].channel = CHANNEL + (uint32_t)i;
    open[CHANNEL + i] = true;
    startup.entries[i] = entries[i];
  }
  for (size_t i = 0; i < argument_count; ++i) {
    startup.arguments[i] = arguments[i];
  }
  return program_start_console(&program, CONSOLE, CAP_SLOT_NULL, CAP_SLOT_NULL,
                               &startup, &ended);
}

static void test_contents(void) {
  // Arguments which look like paths, or are empty, must stay arguments.
  const char* const arguments[] = {"cp", "/", "", "/mnt"};
  struct namespace_entry entries[] = {{.path = "/"}, {.path = "/mnt/usb"}};
  struct program_startup startup;
  reset();
  directory = "/docs";
  assert(start(entries, 2, arguments, 4) == SYS_OK);
  assert(program_get_startup(&startup) == SYS_OK);
  assert(startup.argument_count == 4 && startup.entry_count == 2);
  assert(strcmp(startup.directory, "/docs") == 0);
  for (size_t i = 0; i < 4; ++i) {
    assert(strcmp(startup.arguments[i], arguments[i]) == 0);
  }
  for (size_t i = 0; i < 2; ++i) {
    assert(strcmp(startup.entries[i].path, entries[i].path) == 0);
    assert(startup.entries[i].channel == CHANNEL + i);
  }
  assert(program_get_startup(&startup) != SYS_OK);

  reset();
  assert(start(NULL, 0, NULL, 0) == SYS_OK);
  assert(program_get_startup(&startup) == SYS_OK);
  assert(startup.argument_count == 0 && startup.entry_count == 0);
}

static void test_limits(void) {
  const char* arguments[PROGRAM_MAX_ARGUMENTS];
  struct namespace_entry entries[PROGRAM_MAX_ENTRIES];
  struct program_startup startup;
  for (size_t i = 0; i < PROGRAM_MAX_ARGUMENTS; ++i) {
    arguments[i] = "a";
  }
  for (size_t i = 0; i < PROGRAM_MAX_ENTRIES; ++i) {
    entries[i].path = "/a";
  }
  reset();
  assert(start(entries, PROGRAM_MAX_ENTRIES, arguments,
               PROGRAM_MAX_ARGUMENTS) == SYS_OK);
  assert(program_get_startup(&startup) == SYS_OK);
  assert(startup.argument_count == PROGRAM_MAX_ARGUMENTS &&
         startup.entry_count == PROGRAM_MAX_ENTRIES);

  // The most text which fits, and one byte more.
  static char text[CHANNEL_MAX_MESSAGE_BYTES];
  const char* const long_argument[] = {text};
  memset(text, 'a', LONGEST);
  reset();
  assert(start(NULL, 0, long_argument, 1) == SYS_OK);
  assert(program_get_startup(&startup) == SYS_OK);
  assert(strcmp(startup.arguments[0], text) == 0);
  text[LONGEST] = 'a';
  reset();
  assert(start(NULL, 0, long_argument, 1) == SYS_ERR_INVALID_ARG);

  reset();
  directory = "docs";
  assert(start(entries, 1, arguments, 1) == SYS_ERR_INVALID_ARG);
  assert(count_open() == 0 && destroyed);
  entries[0].path = "a";
  reset();
  assert(start(entries, 1, arguments, 1) == SYS_ERR_INVALID_ARG);
  assert(count_open() == 0 && destroyed);
}

// Whatever fails, the caller is left with nothing to close.
static void test_failures(void) {
  const char* const arguments[] = {"a"};
  struct namespace_entry entries[] = {{.path = "/"}, {.path = "/b"}};
  reset();
  create_result = SYS_ERR_NO_MEM;
  assert(start(entries, 2, arguments, 1) == SYS_ERR_NO_MEM);
  assert(count_open() == 0 && destroyed);
  reset();
  write_result = SYS_ERR_NO_MEM;
  assert(start(entries, 2, arguments, 1) == SYS_ERR_NO_MEM);
  assert(count_open() == 0 && destroyed);
  reset();
  start_result = SYS_ERR_NO_MEM;
  assert(start(entries, 2, arguments, 1) == SYS_ERR_NO_MEM);
  // The message has the entries' channels, and goes away with the program.
  assert(!open[END] && count_open() == 2 && message.sent);
}

static void receive_invalid(uint32_t argument_count, uint32_t entry_count,
                            const char* text, size_t text_size,
                            size_t cap_count) {
  struct program_startup startup;
  const uint32_t header[] = {argument_count, entry_count};
  reset();
  memcpy(message.data, header, sizeof(header));
  memcpy(message.data + sizeof(header), text, text_size);
  message.size = sizeof(header) + text_size;
  message.cap_count = cap_count;
  for (size_t i = 0; i < cap_count; ++i) {
    open[message.caps[i] = CHANNEL + (uint32_t)i] = true;
  }
  message.sent = true;
  assert(program_get_startup(&startup) == SYS_ERR_INVALID_ARG);
  assert(count_open() == 0);
}

static void test_invalid(void) {
  receive_invalid(2, 0, "a\0/", 4, 0);            // An argument is missing.
  receive_invalid(1, 0, "a", 2, 0);               // The directory is missing.
  receive_invalid(1, 0, "a\0/\0b", 6, 0);         // Too much text.
  receive_invalid(1, 0, "a\0/b", 4, 0);           // Without its end.
  receive_invalid(0, 0, "a", 2, 0);               // Directory without a slash.
  receive_invalid(0, 1, "/\0/", 4, 0);            // A path without a channel.
  receive_invalid(0, 1, "/\0/", 4, 2);            // A channel without a path.
  receive_invalid(0, 1, "/\0a", 4, 1);            // Path without a slash.
  receive_invalid(0, 1, "/", 2, 1);               // The path is missing.
  receive_invalid(UINT32_MAX, 0, "a\0/", 4, 0);
  receive_invalid(0, UINT32_MAX, "/\0/", 4, 1);
  struct program_startup startup;
  reset();
  message.sent = true;  // Not even a header.
  assert(program_get_startup(&startup) == SYS_ERR_INVALID_ARG);
}

int main(void) {
  test_contents();
  test_limits();
  test_failures();
  test_invalid();
  puts("Program startup tests passed.");
  return 0;
}
