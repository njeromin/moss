#include "bars.h"

#include <log.h>
#include <stdbool.h>
#include <syscall.h>

#define BAR_IO (1u << 0)
#define BAR_TYPE_MASK (3u << 1)
#define BAR_TYPE_64 (2u << 1)
#define BAR_ADDRESS_MASK (~0xfu)

// Reserve naturally aligned space of at least a page. size is a power of two.
static bool allocate(struct bar_window* window, uint64_t size, uint64_t* out) {
  if (window->slot == CAP_SLOT_NULL) {
    return false;
  }
  uint64_t alignment = size > FRAME_SIZE ? size : FRAME_SIZE;
  if (window->next > UINT64_MAX - (alignment - 1)) {
    return false;
  }
  uint64_t address = (window->next + alignment - 1) & ~(alignment - 1);
  if (address > window->end || alignment > window->end - address) {
    return false;
  }
  window->next = address + alignment;
  *out = address;
  return true;
}

bool bars_assign(struct pci_function at, struct bar_windows* windows,
                 struct bars* bars) {
  *bars = (struct bars){0};
  // Sizing writes temporary addresses, which the device must not respond to.
  uint32_t command = config_read(at, REG_COMMAND) & COMMAND_MASK &
                     ~(COMMAND_IO | COMMAND_MEMORY | COMMAND_BUS_MASTER);
  config_write(at, REG_COMMAND, command);

  bool assigned = false;
  bool complete = true;
  for (unsigned index = 0; index < BAR_COUNT; ++index) {
    unsigned reg = REG_BAR0 + index * 4;
    unsigned bar = index;
    uint32_t original = config_read(at, reg);
    if (original & BAR_IO) {
      continue;
    }
    bool is_64_bit =
        (original & BAR_TYPE_MASK) == BAR_TYPE_64 && index + 1 < BAR_COUNT;

    // Address bits below the size read back as zero.
    config_write(at, reg, UINT32_MAX);
    uint64_t mask = config_read(at, reg) & BAR_ADDRESS_MASK;
    if (is_64_bit) {
      config_write(at, reg + 4, UINT32_MAX);
      mask |= (uint64_t)config_read(at, reg + 4) << 32;
      ++index;
    } else if (mask != 0) {
      mask |= (uint64_t)UINT32_MAX << 32;
    }
    if (mask == 0) {
      continue;  // Not implemented.
    }

    uint64_t size = ~mask + 1;
    uint64_t address = 0;
    bool in_high = is_64_bit && allocate(&windows->mem64, size, &address);
    if (in_high || allocate(&windows->mem32, size, &address)) {
      log_line("pcid: %02x:%02x.%u bar %u at 0x%08llx, %llu KiB", at.bus,
               at.device, at.function, bar, (unsigned long long)address,
               (unsigned long long)((size + 1023) / 1024));
      bars->address[bar] = address;
      bars->size[bar] = size;
      bars->high[bar] = in_high;
      assigned = true;
    } else {
      log_line("pcid: %02x:%02x.%u bar %u does not fit", at.bus, at.device,
               at.function, bar);
      complete = false;
    }
    config_write(at, reg, (uint32_t)address);
    if (is_64_bit) {
      config_write(at, reg + 4, (uint32_t)(address >> 32));
    }
  }

  // Enabling a partly configured device would make it claim address zero.
  if (assigned && complete) {
    config_write(at, REG_COMMAND, command | COMMAND_MEMORY);
  }
  return complete;
}
