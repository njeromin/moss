#include "test_device.h"

#include <syscall.h>
#include <vm.h>

#define DEVICE_SHIFT 15

// PCI configuration registers, as word indices.
#define PCI_IDENTITY 0
#define PCI_COMMAND 1
#define PCI_BAR0 4

bool test_device_open(unsigned device, uint32_t expected_id, uint32_t command,
                      struct test_device* out, bool* found) {
  size_t bar;
  void* config;
  void* regs;
  *found = false;
  if (sys_memory_range_slice(CAP_SLOT_PCI_CONFIG,
                             (size_t)device << DEVICE_SHIFT, FRAME_SIZE,
                             CAP_SLOT_ANY, &out->config_slot) != SYS_OK ||
      vm_map(out->config_slot, 0, MAP_TO_END, PROT_READ | PROT_WRITE,
             &config) != SYS_OK) {
    return false;
  }
  out->config = config;
  if (out->config[PCI_IDENTITY] != expected_id) {
    vm_unmap(config, FRAME_SIZE);
    sys_cap_delete(out->config_slot);
    return true;
  }
  if (sys_memory_range_info(CAP_SLOT_PCI_MEMORY, MEMORY_RANGE_DEVICE_ADDRESS,
                            &bar) != SYS_OK ||
      sys_memory_range_slice(CAP_SLOT_PCI_MEMORY, 0, FRAME_SIZE, CAP_SLOT_ANY,
                             &out->regs_slot) != SYS_OK ||
      vm_map(out->regs_slot, 0, MAP_TO_END, PROT_READ | PROT_WRITE, &regs) !=
          SYS_OK) {
    return false;
  }
  out->regs = regs;
  out->config[PCI_BAR0] = (uint32_t)bar;
  out->config[PCI_COMMAND] = command;
  __sync_synchronize();
  *found = true;
  return true;
}

void test_device_close(const struct test_device* device) {
  device->config[PCI_COMMAND] = 0;
  device->config[PCI_BAR0] = 0;
  vm_unmap(device->regs, FRAME_SIZE);
  sys_cap_delete(device->regs_slot);
  vm_unmap(device->config, FRAME_SIZE);
  sys_cap_delete(device->config_slot);
}
