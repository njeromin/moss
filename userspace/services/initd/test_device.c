#include "test_device.h"

#include <syscall.h>

#define CONFIG_VADDR 0x11020000ULL
#define REGS_VADDR 0x11030000ULL
#define DEVICE_SHIFT 15

// PCI configuration registers, as word indices.
#define PCI_IDENTITY 0
#define PCI_COMMAND 1
#define PCI_BAR0 4

bool test_device_open(unsigned device, uint32_t expected_id, uint32_t command,
                      struct test_device* out, bool* found) {
  size_t bar;
  *found = false;
  if (sys_memory_range_slice(CAP_SLOT_PCI_CONFIG,
                             (size_t)device << DEVICE_SHIFT, FRAME_SIZE,
                             CAP_SLOT_ANY, &out->config_slot) != SYS_OK ||
      sys_vspace_map(CAP_SLOT_VSPACE, out->config_slot, CONFIG_VADDR, 0,
                     MAP_TO_END, PROT_READ | PROT_WRITE) != SYS_OK) {
    return false;
  }
  out->config = (volatile uint32_t*)CONFIG_VADDR;
  out->regs = (volatile uint32_t*)REGS_VADDR;
  if (out->config[PCI_IDENTITY] != expected_id) {
    sys_vspace_unmap(CAP_SLOT_VSPACE, CONFIG_VADDR, FRAME_SIZE);
    sys_cap_delete(out->config_slot);
    return true;
  }
  if (sys_memory_range_info(CAP_SLOT_PCI_MEMORY, MEMORY_RANGE_DEVICE_ADDRESS,
                            &bar) != SYS_OK ||
      sys_memory_range_slice(CAP_SLOT_PCI_MEMORY, 0, FRAME_SIZE, CAP_SLOT_ANY,
                             &out->regs_slot) != SYS_OK ||
      sys_vspace_map(CAP_SLOT_VSPACE, out->regs_slot, REGS_VADDR, 0, MAP_TO_END,
                     PROT_READ | PROT_WRITE) != SYS_OK) {
    return false;
  }
  out->config[PCI_BAR0] = (uint32_t)bar;
  out->config[PCI_COMMAND] = command;
  __sync_synchronize();
  *found = true;
  return true;
}

void test_device_close(const struct test_device* device) {
  device->config[PCI_COMMAND] = 0;
  device->config[PCI_BAR0] = 0;
  sys_vspace_unmap(CAP_SLOT_VSPACE, REGS_VADDR, FRAME_SIZE);
  sys_cap_delete(device->regs_slot);
  sys_vspace_unmap(CAP_SLOT_VSPACE, CONFIG_VADDR, FRAME_SIZE);
  sys_cap_delete(device->config_slot);
}
