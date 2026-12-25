/* Host test of the reader for .service files. Run from the repository root:
 cc -std=gnu11 -g -O1 -Wall -Wextra -Werror \
 -fsanitize=undefined -fsanitize-undefined-trap-on-error \
 -Icommon/include -Iuserspace/libs/libservices/include \
 tests/services/config_test.c userspace/libs/libservices/src/config.c \
 -o /tmp/services_config_test && /tmp/services_config_test
 */
#undef NDEBUG
#include <assert.h>
#include <services/config.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct error_log {
  unsigned count;
  unsigned last_line;
  const char* last_problem;
};

static void record_error(unsigned line, const char* problem, void* context) {
  struct error_log* log = context;
  ++log->count;
  log->last_line = line;
  log->last_problem = problem;
}

static bool parse_text(const char* name, const char* content,
                       struct service_spec* spec, struct error_log* log) {
  memset(log, 0, sizeof(*log));
  char* copy = strdup(content);
  bool ok = service_spec_parse(name, copy, spec, record_error, log);
  free(copy);
  return ok;
}

static void expect_error(const char* name, const char* content,
                         unsigned expected_line, const char* expected_text) {
  struct service_spec spec;
  struct error_log log;
  assert(!parse_text(name, content, &spec, &log));
  assert(log.count > 0);
  if (expected_line != 0) {
    assert(log.last_line == expected_line);
  }
  if (log.last_problem == NULL || strstr(log.last_problem, expected_text) == NULL) {
    printf("unexpected error for %s: line %u: %s\n", name, log.last_line,
           log.last_problem != NULL ? log.last_problem : "none");
    exit(1);
  }
}

static void test_filenames(void) {
  char name[32];
  assert(service_filename_to_name("shell.service", name, sizeof(name)));
  assert(strcmp(name, "shell") == 0);
  assert(service_filename_to_name("virtio-gpu.service", name, sizeof(name)));
  assert(strcmp(name, "virtio-gpu") == 0);

  assert(!service_filename_to_name("README", name, sizeof(name)));
  assert(!service_filename_to_name(".service", name, sizeof(name)));
  assert(!service_filename_to_name(".hidden.service", name, sizeof(name)));
  assert(!service_filename_to_name("sub/shell.service", name, sizeof(name)));
  assert(!service_filename_to_name("a b.service", name, sizeof(name)));
  assert(!service_filename_to_name("shell.service.bak", name, sizeof(name)));
  assert(!service_filename_to_name("toolongname.service", name, 4));
}

static void test_valid_specs(void) {
  struct service_spec spec;
  struct error_log log;

  // Regular program service with quotes, comments, memory, args, restart.
  assert(parse_text(
      "shell",
      "# Interactive shell\n"
      "\n"
      "program   shell # comment\r\n"
      "args      --login \"hello world\"\n"
      "for       console\n"
      "after     mounts console\n"
      "needs     console\n"
      "uses      console clock rng mounts\n"
      "memory    4M\n"
      "restart   always\n",
      &spec, &log));
  assert(log.count == 0);
  assert(strcmp(spec.name, "shell") == 0);
  assert(strcmp(spec.program, "shell") == 0);
  assert(spec.device_kind == SERVICE_DEVICE_NONE);
  assert(spec.internal == SERVICE_INTERNAL_NONE);
  assert(spec.args.count == 2);
  assert(strcmp(spec.args.items[0], "--login") == 0);
  assert(strcmp(spec.args.items[1], "hello world") == 0);
  assert(strcmp(spec.for_resource, "console") == 0);
  assert(spec.after.count == 2);
  assert(spec.needs.count == 1);
  assert(spec.uses.count == 4);
  assert(service_string_list_contains(&spec.uses, "clock"));
  assert(!service_string_list_contains(&spec.uses, "gpu"));
  assert(spec.memory_reserved == 4 * 1024 * 1024);
  assert(spec.memory_limit == MEMORY_UNLIMITED);
  assert(spec.restart == SERVICE_RESTART_ALWAYS);
  assert(!spec.disabled);
  service_spec_free(&spec);

  // DTB device driver.
  assert(parse_text("clock",
                    "program goldfishrtcd\n"
                    "device dtb:google,goldfish-rtc\n"
                    "provides clock\n",
                    &spec, &log));
  assert(spec.device_kind == SERVICE_DEVICE_DTB);
  assert(strcmp(spec.device_match, "google,goldfish-rtc") == 0);
  assert(service_string_list_contains(&spec.provides, "clock"));
  service_spec_free(&spec);

  // PCI device manager.
  assert(parse_text("pci",
                    "program pcid\n"
                    "device pci\n"
                    "after clock\n"
                    "provides block rng console\n",
                    &spec, &log));
  assert(spec.device_kind == SERVICE_DEVICE_PCI);
  assert(spec.provides.count == 3);
  service_spec_free(&spec);

  // Internal mounts step.
  assert(parse_text("mounts",
                    "internal mounts\n"
                    "after pci\n"
                    "provides mounts\n",
                    &spec, &log));
  assert(spec.internal == SERVICE_INTERNAL_MOUNTS);
  assert(spec.program == NULL);
  service_spec_free(&spec);

  // Disk program with reserved + limit memory.
  assert(parse_text("displayd",
                    "program /bin/displayd\n"
                    "memory 512K 16M\n"
                    "restart never\n",
                    &spec, &log));
  assert(strcmp(spec.program, "/bin/displayd") == 0);
  assert(spec.memory_reserved == 512 * 1024);
  assert(spec.memory_limit == 16 * 1024 * 1024);
  assert(spec.restart == SERVICE_RESTART_NEVER);
  service_spec_free(&spec);

  // Override file containing only disabled.
  assert(parse_text("shell", "disabled\n", &spec, &log));
  assert(spec.disabled);
  service_spec_free(&spec);
}

static void test_dynamic_growth(void) {
  // Exceed typical small fixed limits (e.g. > 24 items in uses and args).
  char text[4096];
  size_t pos = (size_t)snprintf(text, sizeof(text), "program /bin/big\nuses");
  for (int i = 0; i < 30; ++i) {
    pos += (size_t)snprintf(text + pos, sizeof(text) - pos, " cap%d", i);
  }
  pos += (size_t)snprintf(text + pos, sizeof(text) - pos, "\nargs");
  for (int i = 0; i < 30; ++i) {
    pos += (size_t)snprintf(text + pos, sizeof(text) - pos, " arg%d", i);
  }
  snprintf(text + pos, sizeof(text) - pos, "\n");

  struct service_spec spec;
  struct error_log log;
  assert(parse_text("big", text, &spec, &log));
  assert(spec.uses.count == 30);
  assert(spec.args.count == 30);
  assert(strcmp(spec.uses.items[0], "cap0") == 0);
  assert(strcmp(spec.uses.items[29], "cap29") == 0);
  assert(strcmp(spec.args.items[29], "arg29") == 0);
  service_spec_free(&spec);
}

static void test_errors(void) {
  expect_error("bad/name", "program x\n", 0, "invalid service name");
  expect_error("empty", "# nothing here\n", 0, "needs a program or internal");
  expect_error("both", "program a\ninternal mounts\n", 0,
               "both internal and program");
  expect_error("devonly", "device pci\n", 0, "device service needs a program");
  expect_error("devbad", "program pcid\ndevice pci\nrestart always\n", 0,
               "cannot use args, for, uses, or restart");
  expect_error("intbad", "internal mounts\nmemory 1M\n", 0,
               "cannot use program settings");
  expect_error("quote", "program \"shell\n", 1, "missing closing quote");
  expect_error("unknown", "program shell\nfoo bar\n", 2, "unknown setting");
  expect_error("badprog", "program /bin/../x\n", 1, "absolute path");
  expect_error("badmem1", "program a\nmemory 4X\n", 2, "invalid memory size");
  expect_error("badmem2", "program a\nmemory 8M 4M\n", 2,
               "larger than the limit");
  expect_error("baddev", "program a\ndevice usb\n", 2,
               "pci, pci:vvvv:dddd, or dtb:<compatible>");
  expect_error("badpci1", "program a\ndevice pci:1af4\n", 2, "vvvv:dddd");
  expect_error("badpci2", "program a\ndevice pci:1af4:1042,\n", 2, "vvvv:dddd");
  expect_error("baddtb", "program a\ndevice dtb:\n", 2, "compatible string");
  expect_error("badrestart", "program a\nrestart sometimes\n", 2,
               "never or always");
  expect_error("extra", "program a b\n", 1, "something after the end");
  expect_error("dupprog", "program a\nprogram b\n", 2, "already set");
  expect_error("badname", "program a\nuses /bad\n", 2, "contain slashes");
  expect_error("emptyuses", "program a\nuses\n", 2, "at least one capability");
}

int main(void) {
  test_filenames();
  test_valid_specs();
  test_dynamic_growth();
  test_errors();
  puts("Service config tests passed.");
  return 0;
}
