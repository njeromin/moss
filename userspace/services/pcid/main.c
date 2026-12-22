#include <log.h>
#include <memory_range.h>
#include <stdbool.h>
#include <syscall.h>
#include <common/fdt.h>
#include <common/fdt_pci.h>
#include "bars.h"
#include "config.h"

#define DEVICES_PER_BUS 32
#define FUNCTIONS_PER_DEVICE 8
#define NO_DEVICE 0xffff
#define DEVICE_TREE_VADDR 0x20000000ULL

static const void* dtb;
static struct fdt_node bridge;

// Devices behind bridges are not configured, so only look at the root bus.
static void report_interrupt(struct pci_function at) {
  uint32_t line;
  unsigned pin = INTERRUPT_PIN(config_read(at, REG_INTERRUPT));
  if (at.bus == 0 && pin != 0 &&
      fdt_pci_interrupt_line(dtb, &bridge, at.device, pin, &line) == 0) {
    log_line("pcid: %02x:%02x.%u interrupt line %u", at.bus, at.device,
             at.function, line);
  }
}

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
    report_interrupt(at);
  }
  return true;
}

static int map_config(size_t* size) {
  int err = sys_memory_range_info(CAP_SLOT_PCI_CONFIG, MEMORY_RANGE_SIZE, size);
  if (err != SYS_OK) {
    return err;
  }
  return sys_vspace_map(CAP_SLOT_VSPACE, CAP_SLOT_PCI_CONFIG, CONFIG_VADDR, 0,
                        MAP_TO_END, PROT_READ | PROT_WRITE);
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
  size_t dtb_size;
  if (err == SYS_OK) {
    err = memory_range_map(CAP_SLOT_DEVICE_TREE, DEVICE_TREE_VADDR, &dtb,
                           &dtb_size);
  }
  if (err == SYS_OK &&
      fdt_find_compatible(dtb, "pci-host-ecam-generic", &bridge) != 0) {
    err = SYS_ERR_NOT_FOUND;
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
