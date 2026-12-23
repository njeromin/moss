#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <memory/user_space.h>
#include <sync/spinlock.h>
#include <ipc/futex.h>
#include <proc/capabilities.h>

struct memory_budget;
struct task;

struct process {
  size_t pid;
  // Capabilities to the process or its capability table, its tasks, and callers
  // using it. Capabilities in its own table are not counted. Keeps this structure,
  // but not what the process owns.
  size_t references;
  // Pays for this structure too, so it lasts at least as long.
  struct memory_budget* budget;

  // Protects the list of tasks, setting dying, and how it ended.
  struct spinlock lock;
  // Tasks which have been started and have not exited. Each keeps itself alive.
  struct task* tasks;
  // Set once and never cleared. No more tasks can start, and those in the list
  // exit instead of returning to user mode. Everything the process owns is
  // released once the list is empty.
  bool dying;
  // VSPACE_ALIVE until it is dying, and then why it is.
  uint32_t state;
  int exit_status;

  struct user_space memory_space;
  struct capability_table capabilities;
  struct futexes futexes;

  struct process* next_unused;  // While waiting to be destroyed.
};

int processes_init(void);

// Create a process without any tasks, which pays for itself. This takes over the
// budget, even if it fails. The caller owns a reference.
struct process* process_create(struct memory_budget* budget);

void process_retain(struct process* proc);
// Dropping the last reference destroys a process which was never started.
void process_release(struct process* proc);

// End a process. Its memory and capabilities are released before this returns if
// it has no running tasks, and otherwise soon after, by the last task to exit.
// The caller must hold a reference. If a task ends its own process, it must exit.
// The state and status say why, and are ignored if the process was ending already.
void process_kill(struct process* proc, uint32_t state, int status);

struct process_end {
  uint32_t state;
  int status;
};
struct process_end process_get_end(struct process* proc);

// Release everything which a process owns, and what is reserved for it. For process_kill and the last task to
// exit, once the process is dying and has no tasks.
void process_teardown(struct process* proc);

// The process whose capability table this is.
struct process* process_from_capabilities(struct capability_table* table);
