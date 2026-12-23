#include <memory_range.h>

#include <syscall.h>
#include <vm.h>

int memory_range_map(uint32_t slot, const void** data, size_t* size) {
  size_t offset;
  void* address;
  int err = sys_memory_range_info(slot, MEMORY_RANGE_SIZE, size);
  if (err == SYS_OK) {
    err = sys_memory_range_info(slot, MEMORY_RANGE_PAGE_OFFSET, &offset);
  }
  if (err == SYS_OK) {
    err = vm_map(slot, 0, MAP_TO_END, PROT_READ, &address);
  }
  if (err == SYS_OK) {
    *data = (const uint8_t*)address + offset;
  }
  return err;
}
