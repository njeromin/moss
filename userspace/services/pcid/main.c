#include <log.h>
#include <stdbool.h>
#include <syscall.h>
#include "bars.h"
#include "config.h"

#define DEVICES_PER_BUS 32
#define FUNCTIONS_PER_DEVICE 8
#define NO_DEVICE 0xffff

// Report and configure a function. Returns whether it exists.
static bool add_function(struct pci_function at, struct bar_window* window) {
  uint32_t id = config_read(at, REG_ID);
  if ((id & 0xffff) == NO_DEVICE) {
    return false;
  }
  log_line("pcid: %02x:%02x.%u %04x:%04x class %06x", at.bus, at.device,
           at.function, id & 0xffff, id >> 16, config_read(at, REG_CLASS) >> 8);
  if (HEADER_TYPE(config_read(at, REG_HEADER)) == HEADER_TYPE_DEVICE) {
    bars_assign(at, window);
  }
  return true;
}

static int map_config(size_t* size) {
  int err = sys_memory_range_info(CAP_SLOT_PCI_CONFIG, MEMORY_RANGE_SIZE, size);
  if (err != SYS_OK) {
    return err;
  }
  return sys_vspace_map(CAP_SLOT_VSPACE, CAP_SLOT_PCI_CONFIG, CONFIG_VADDR,
                        PROT_READ | PROT_WRITE);
}

static int find_window(struct bar_window* window) {
  size_t address;
  size_t size;
  int err = sys_memory_range_info(CAP_SLOT_PCI_MEMORY,
                                  MEMORY_RANGE_DEVICE_ADDRESS, &address);
  if (err == SYS_OK) {
    err = sys_memory_range_info(CAP_SLOT_PCI_MEMORY, MEMORY_RANGE_SIZE, &size);
  }
  if (err == SYS_OK) {
    window->next = address;
    window->end = address + size;
  }
  return err;
}

int main(void) {
  size_t config_size;
  struct bar_window window;
  int err = map_config(&config_size);
  if (err == SYS_OK) {
    err = find_window(&window);
  }
  if (err != SYS_OK) {
    log_line("pcid: cannot access the host bridge (error -%u)", (unsigned)-err);
    return 1;
  }

  // Bridges are not configured yet, so this finds devices on the root bus and
  // on any bus which firmware has already numbered.
  unsigned count = 0;
  for (unsigned bus = 0; bus < config_size >> BUS_SHIFT; ++bus) {
    for (unsigned device = 0; device < DEVICES_PER_BUS; ++device) {
      struct pci_function at = {.bus = bus, .device = device};
      if (!add_function(at, &window)) {
        continue;
      }
      ++count;
      // Single-function devices may respond to every function number.
      if (!(config_read(at, REG_HEADER) & HEADER_MULTI_FUNCTION)) {
        continue;
      }
      for (at.function = 1; at.function < FUNCTIONS_PER_DEVICE; ++at.function) {
        count += add_function(at, &window);
      }
    }
  }
  log_line("pcid: found %u functions", count);
  return 0;
}
