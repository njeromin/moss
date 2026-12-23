#pragma once

#include <stdbool.h>
#include <stdint.h>

// A PCI device on the root bus, set up by a test before pcid takes over the bus.
struct test_device {
  uint32_t config_slot;
  uint32_t regs_slot;
  volatile uint32_t* config;
  volatile uint32_t* regs;  // The first page of BAR 0.
};

#define PCI_COMMAND_MEMORY 0x2
#define PCI_COMMAND_BUS_MASTER 0x4

// Set up the device if it has the expected ID. Returns false on failure; *found
// says whether the device exists. Only one can be open at a time.
bool test_device_open(unsigned device, uint32_t expected_id, uint32_t command,
                      struct test_device* out, bool* found);

// Leave the device as it was for pcid.
void test_device_close(const struct test_device* device);
