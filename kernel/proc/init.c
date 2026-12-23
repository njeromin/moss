#include <proc/init.h>

#include <memory/budget.h>
#include <memory/frame.h>
#include <memory/user_space.h>
#include <dma/frame.h>
#include <proc/capabilities.h>
#include <proc/process.h>
#include <proc/task.h>
#include "core/panic.h"

void init_proc_system() {
  if (init_memory_budgets() != 0 || init_frames() != 0 ||
      init_user_spaces() != 0 || init_dma_frames() != 0) {
    kpanic("Failed to initialise user memory.");
  }

  if (processes_init() != 0) {
    kpanic("Failed to initialise processes system.");
  }

  if (tasks_init() != 0) {
    kpanic("Failed to initialise tasks system.");
  }
}
