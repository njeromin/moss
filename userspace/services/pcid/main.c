#include <log.h>
#include <memory_range.h>
#include <stdbool.h>
#include <syscall.h>
#include <vm.h>
#include <common/fdt.h>
#include <common/fdt_pci.h>
#include <pci/devices.h>
#include "bars.h"
#include "config.h"
#include "drivers.h"

#define DEVICES_PER_BUS 32
#define FUNCTIONS_PER_DEVICE 8
#define NO_DEVICE 0xffff

volatile uint8_t* config_space;

static const void* dtb;
static struct fdt_node bridge;

// Devices behind bridges are not configured, so only look at the root bus.
static bool find_interrupt(struct pci_function at, uint32_t* line) {
  unsigned pin = INTERRUPT_PIN(config_read(at, REG_INTERRUPT));
  if (at.bus != 0 || pin == 0 ||
      fdt_pci_interrupt_line(dtb, &bridge, at.device, pin, line) != 0) {
    return false;
  }
  log_line("pcid: %02x:%02x.%u interrupt line %u", at.bus, at.device,
           at.function, *line);
  return true;
}

// Report and configure a function. Returns whether it exists.
static bool add_function(struct pci_function at, struct bar_windows* windows) {
  uint32_t id = config_read(at, REG_ID);
  if ((id & 0xffff) == NO_DEVICE) {
    return false;
  }
  log_line("pcid: %02x:%02x.%u %04x:%04x class %06x", at.bus, at.device,
           at.function, id & 0xffff, id >> 16, config_read(at, REG_CLASS) >> 8);
  if (HEADER_TYPE(config_read(at, REG_HEADER)) == HEADER_TYPE_DEVICE) {
    struct bars bars;
    uint32_t line;
    bool placed = bars_assign(at, windows, &bars);
    bool has_interrupt = find_interrupt(at, &line);
    const struct driver* driver = driver_find(id);
    if (driver != NULL && placed && has_interrupt) {
      driver_start(driver, at, windows, &bars, line);
    } else if (driver != NULL) {
      log_line("pcid: %02x:%02x.%u cannot be used", at.bus, at.device,
               at.function);
    }
  }
  return true;
}

static int map_config(size_t* size) {
  int err = sys_memory_range_info(CAP_SLOT_PCI_CONFIG, MEMORY_RANGE_SIZE, size);
  void* address;
  if (err == SYS_OK) {
    err = vm_map(CAP_SLOT_PCI_CONFIG, 0, MAP_TO_END, PROT_READ | PROT_WRITE,
                 &address);
  }
  if (err == SYS_OK) {
    config_space = address;
  }
  return err;
}

static int find_window(uint32_t slot, struct bar_window* window) {
  *window = (struct bar_window){0};
  size_t address;
  size_t size;
  int err = sys_memory_range_info(slot, MEMORY_RANGE_DEVICE_ADDRESS, &address);
  if (err == SYS_OK) {
    err = sys_memory_range_info(slot, MEMORY_RANGE_SIZE, &size);
  }
  if (err == SYS_OK) {
    window->slot = slot;
    window->start = address;
    window->next = address;
    window->end = address + size;
  }
  return err;
}

static int run(void) {
  size_t config_size;
  struct bar_windows windows;
  int err = map_config(&config_size);
  if (err == SYS_OK) {
    err = find_window(CAP_SLOT_PCI_MEMORY, &windows.mem32);
  }
  if (err == SYS_OK) {
    int high_err = find_window(CAP_SLOT_PCI_MEMORY64, &windows.mem64);
    if (high_err != SYS_OK && high_err != SYS_ERR_INVALID_CAP) {
      err = high_err;
    }
  }
  size_t dtb_size;
  if (err == SYS_OK) {
    err = memory_range_map(CAP_SLOT_DEVICE_TREE, &dtb, &dtb_size);
  }
  if (err == SYS_OK &&
      fdt_find_compatible(dtb, "pci-host-ecam-generic", &bridge) != 0) {
    err = SYS_ERR_NOT_FOUND;
  }
  if (err == SYS_OK) {
    err = drivers_init();
  }
  if (err != SYS_OK) {
    log_line("pcid: cannot start (error -%u)", (unsigned)-err);
    return 1;
  }

  // Bridges are not configured yet, so this finds devices on the root bus and
  // on any bus which firmware has already numbered.
  unsigned count = 0;
  for (unsigned bus = 0; bus < config_size >> BUS_SHIFT; ++bus) {
    for (unsigned device = 0; device < DEVICES_PER_BUS; ++device) {
      struct pci_function at = {.bus = bus, .device = device};
      if (!add_function(at, &windows)) {
        continue;
      }
      ++count;
      // Single-function devices may respond to every function number.
      if (!(config_read(at, REG_HEADER) & HEADER_MULTI_FUNCTION)) {
        continue;
      }
      for (at.function = 1; at.function < FUNCTIONS_PER_DEVICE; ++at.function) {
        count += add_function(at, &windows);
      }
    }
  }
  log_line("pcid: found %u functions", count);
  return 0;
}

int main(void) {
  int result = run();
  // Exiting does not close it, and this shows that there are no more devices.
  sys_cap_delete(PCID_SLOT_DEVICES);
  return result;
}
