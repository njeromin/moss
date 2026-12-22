#include <log.h>
#include <stdbool.h>
#include <syscall.h>

// Aligned to 2 MiB so that the kernel can use large pages.
#define CONFIG_VADDR 0x40000000ULL

#define BUS_SHIFT 20
#define DEVICE_SHIFT 15
#define FUNCTION_SHIFT 12
#define DEVICES_PER_BUS 32
#define FUNCTIONS_PER_DEVICE 8

// Configuration space registers, read 32 bits at a time.
#define REG_ID 0x00
#define REG_CLASS 0x08
#define REG_HEADER 0x0c
#define NO_DEVICE 0xffff
#define HEADER_MULTI_FUNCTION (1u << 23)

static uint32_t config_read(unsigned bus, unsigned device, unsigned function,
                            unsigned reg) {
  uintptr_t address = CONFIG_VADDR + ((uintptr_t)bus << BUS_SHIFT) +
                      (device << DEVICE_SHIFT) + (function << FUNCTION_SHIFT) +
                      reg;
  return *(const volatile uint32_t*)address;
}

// Returns whether the function exists.
static bool report_function(unsigned bus, unsigned device, unsigned function) {
  uint32_t id = config_read(bus, device, function, REG_ID);
  if ((id & 0xffff) == NO_DEVICE) {
    return false;
  }
  log_line("pcid: %02x:%02x.%u %04x:%04x class %06x", bus, device, function,
           id & 0xffff, id >> 16,
           config_read(bus, device, function, REG_CLASS) >> 8);
  return true;
}

int main(void) {
  size_t size;
  int err =
      sys_memory_range_info(CAP_SLOT_PCI_CONFIG, MEMORY_RANGE_SIZE, &size);
  if (err == SYS_OK) {
    err = sys_vspace_map(CAP_SLOT_VSPACE, CAP_SLOT_PCI_CONFIG, CONFIG_VADDR,
                         PROT_READ | PROT_WRITE);
  }
  if (err != SYS_OK) {
    log_line("pcid: cannot map configuration space (error -%u)",
             (unsigned)-err);
    return 1;
  }

  // Bridges are not configured yet, so this finds devices on the root bus and
  // on any bus which firmware has already numbered.
  unsigned count = 0;
  for (unsigned bus = 0; bus < size >> BUS_SHIFT; ++bus) {
    for (unsigned device = 0; device < DEVICES_PER_BUS; ++device) {
      if (!report_function(bus, device, 0)) {
        continue;
      }
      ++count;
      // Single-function devices may respond to every function number.
      if (!(config_read(bus, device, 0, REG_HEADER) & HEADER_MULTI_FUNCTION)) {
        continue;
      }
      for (unsigned function = 1; function < FUNCTIONS_PER_DEVICE; ++function) {
        count += report_function(bus, device, function);
      }
    }
  }
  log_line("pcid: found %u functions", count);
  return 0;
}
