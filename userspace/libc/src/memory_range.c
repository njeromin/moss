#include <memory_range.h>

#include <syscall.h>

int memory_range_map(uint32_t slot, uintptr_t vaddr, const void** data,
                     size_t* size) {
  size_t offset;
  int err = sys_memory_range_info(slot, MEMORY_RANGE_SIZE, size);
  if (err == SYS_OK) {
    err = sys_memory_range_info(slot, MEMORY_RANGE_PAGE_OFFSET, &offset);
  }
  if (err == SYS_OK) {
    err =
        sys_vspace_map(CAP_SLOT_VSPACE, slot, vaddr, 0, MAP_TO_END, PROT_READ);
  }
  if (err == SYS_OK) {
    *data = (const uint8_t*)vaddr + offset;
  }
  return err;
}
