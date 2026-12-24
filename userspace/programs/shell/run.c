#include "run.h"

#include <stdbool.h>
#include <stdlib.h>
#include <syscall.h>
#include <fsd/client.h>
#include <program/console.h>
#include <rng/client.h>
#include <serial/client.h>
#include "console.h"

#define MAX_PROGRAM_SIZE (16 * 1024 * 1024)
// Programs leave this for the shell, which needs memory to send what they print and to
// stop them.
#define MEMORY_KEPT (1024 * 1024)
// How long to wait for a program to be gone after stopping it.
#define STOP_NS 1000000000ULL

#define WAKE_KEY 0x1
#define WAKE_OUTPUT 0x2
#define WAKE_ENDED 0x4

struct running {
  uint32_t process;
  uint32_t console;  // Our end of the program's console.
  uint32_t ended;
};

// Given to every program. CAP_SLOT_NULL if there is none.
static uint32_t clock = CAP_SLOT_NULL;
static uint32_t rng = CAP_SLOT_NULL;

void run_init(void) {
  size_t size;
  if (sys_frame_info(PROGRAM_SLOT_CLOCK, &size) == SYS_OK) {
    clock = PROGRAM_SLOT_CLOCK;
  }
  int err = sys_object_wait_one(PROGRAM_SLOT_RNG, SIGNAL_READABLE, 0, NULL);
  if (err == SYS_OK || err == SYS_ERR_TIMED_OUT) {
    rng = PROGRAM_SLOT_RNG;
  }
}

static const char* read_file(uint32_t file, uint64_t file_size, void** contents,
                             size_t* size) {
  if (file_size > MAX_PROGRAM_SIZE) {
    return "is too large to run";
  }
  uint8_t* data = malloc((size_t)file_size);
  if (data == NULL) {
    return "not enough memory";
  }
  size_t used = 0;
  while (used < file_size) {
    size_t actual;
    int status =
        fsd_client_read(file, used, data + used, file_size - used, &actual);
    if (status != FSD_SUCCESS || actual == 0) {
      free(data);
      return "cannot be read";
    }
    used += actual;
  }
  *contents = data;
  *size = used;
  return NULL;
}

static const char* describe(int err) {
  switch (err) {
    case SYS_ERR_INVALID_ARG:
      return "is not a program for this machine";
    case SYS_ERR_NO_MEM:
      return "not enough memory";
    default:
      return "cannot be started";
  }
}

static int start(const struct program* program,
                 const struct program_startup* startup,
                 struct running* running) {
  uint32_t program_end;
  // Keep the process, to be able to stop it.
  int err = sys_cap_copy(program->vspace, CAP_SLOT_CNODE, CAP_SLOT_ANY, 0,
                         &running->process);
  if (err != SYS_OK) {
    program_destroy(program);
    program_close_entries(startup);
    return err;
  }
  err = sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &running->console,
                           &program_end);
  if (err != SYS_OK) {
    program_destroy(program);
    program_close_entries(startup);
    sys_cap_delete(running->process);
    return err;
  }
  uint32_t child_rng = CAP_SLOT_NULL;
  if (rng != CAP_SLOT_NULL && rng_clone(rng, &child_rng) != 0) {
    child_rng = CAP_SLOT_NULL;
  }
  err = program_start_console(program, program_end, clock, child_rng, startup,
                              &running->ended);
  if (err != SYS_OK) {
    sys_cap_delete(running->console);
    sys_cap_delete(running->process);
  }
  return err;
}

// Show one message from the program. Returns false if there is none.
static bool pass_output(const struct running* running) {
  static uint8_t data[CHANNEL_MAX_MESSAGE_BYTES];
  uint32_t caps[CHANNEL_MAX_MESSAGE_CAPS];
  size_t size;
  size_t cap_count;
  if (sys_channel_read(running->console, data, sizeof(data), &size, caps,
                       CHANNEL_MAX_MESSAGE_CAPS, &cap_count) != SYS_OK) {
    return false;
  }
  for (size_t i = 0; i < cap_count; ++i) {
    sys_cap_delete(caps[i]);
  }
  console_write(data, size);
  return true;
}

enum key_result { KEYS_NONE, KEYS_PASSED, KEYS_STOP };

static enum key_result pass_keys(const struct running* running) {
  char keys[SERIAL_MAX_INPUT];
  size_t size;
  int err = serial_read(PROGRAM_SLOT_CONSOLE, keys, 0, &size);
  if (err != SYS_OK) {
    return err == SYS_ERR_TIMED_OUT ? KEYS_NONE : KEYS_STOP;
  }
  for (size_t i = 0; i < size; ++i) {
    if (keys[i] == KEY_INTERRUPT) {
      console_print("^C");
      return KEYS_STOP;
    }
  }
  if (sys_channel_write(running->console, keys, size, NULL, 0) ==
      SYS_ERR_WOULD_BLOCK) {
    console_print("\a");  // The program is not reading, so these are lost.
  }
  return KEYS_PASSED;
}

static bool has_ended(const struct running* running, uint64_t timeout_ns) {
  return sys_object_wait_one(running->ended, SIGNAL_PEER_CLOSED, timeout_ns,
                             NULL) == SYS_OK;
}

static size_t query(const struct running* running, uint32_t field) {
  size_t value = 0;
  sys_vspace_info(running->process, field, &value);
  return value;
}

static int bind(const struct running* running, uint32_t wake) {
  int err =
      sys_channel_bind(PROGRAM_SLOT_CONSOLE,
                       SIGNAL_READABLE | SIGNAL_PEER_CLOSED, wake, WAKE_KEY);
  if (err == SYS_OK) {
    err =
        sys_channel_bind(running->console, SIGNAL_READABLE, wake, WAKE_OUTPUT);
  }
  if (err == SYS_OK) {
    err =
        sys_channel_bind(running->ended, SIGNAL_PEER_CLOSED, wake, WAKE_ENDED);
  }
  return err;
}

static void attend(const struct running* running, uint32_t wake) {
  for (;;) {
    // What it sent before ending is still to be shown.
    bool ended = has_ended(running, 0);
    bool output = pass_output(running);
    enum key_result keys = pass_keys(running);
    if (keys == KEYS_STOP || (ended && !output)) {
      return;
    }
    if (!ended && !output && keys == KEYS_NONE) {
      uint64_t bits;
      if (sys_notification_wait(wake, TIMEOUT_FOREVER, &bits) != SYS_OK) {
        return;
      }
    }
  }
}

const char* run(uint32_t file, uint64_t file_size, const struct program_startup* startup, int* status) {
  *status = 0;
  void* contents;
  size_t size;
  const char* problem = read_file(file, file_size, &contents, &size);
  fsd_client_close(file);
  if (problem != NULL) {
    program_close_entries(startup);
    return problem;
  }
  struct program program;
  // It can use all memory which is not needed for the shell or the services.
  size_t available = 0;
  sys_vspace_info(CAP_SLOT_VSPACE, VSPACE_MEMORY_AVAILABLE, &available);
  int err = available > MEMORY_KEPT
                ? program_load(contents, size, 0, available - MEMORY_KEPT,
                               &program)
                : SYS_ERR_NO_MEM;
  free(contents);
  if (err != SYS_OK) {
    program_close_entries(startup);
    return describe(err);
  }
  struct running running;
  err = start(&program, startup, &running);
  if (err != SYS_OK) {
    return err == SYS_ERR_NO_MEM ? "not enough memory" : "cannot be started";
  }

  uint32_t wake;
  err = sys_notification_create(CAP_SLOT_ANY, &wake);
  if (err == SYS_OK) {
    err = bind(&running, wake);
    if (err == SYS_OK) {
      attend(&running, wake);
    }
    sys_channel_bind(PROGRAM_SLOT_CONSOLE, 0, CAP_SLOT_NULL, 0);
    sys_cap_delete(wake);
  }
  // It has not ended by itself if Ctrl-C was pressed.
  bool crashed = query(&running, VSPACE_STATE) == VSPACE_CRASHED;
  *status = (int)query(&running, VSPACE_EXIT_STATUS);
  // It may still be running, even if it closed the channel which shows that.
  sys_vspace_destroy(running.process);
  has_ended(&running, STOP_NS);
  sys_cap_delete(running.console);
  sys_cap_delete(running.ended);
  if (err != SYS_OK) {
    return "cannot be attended to";
  }
  return crashed ? "crashed" : NULL;
}
