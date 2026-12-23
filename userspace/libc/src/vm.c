#include <vm.h>

#include <syscall.h>

int vm_map(uint32_t slot, size_t offset, size_t size, uint32_t access,
           void** address) {
  uintptr_t mapped;
  int err = sys_vspace_map(CAP_SLOT_VSPACE, slot, VADDR_ANY, offset, size,
                           access, &mapped);
  if (err == SYS_OK) {
    *address = (void*)mapped;
  }
  return err;
}

int vm_unmap(const volatile void* address, size_t size) {
  return sys_vspace_unmap(CAP_SLOT_VSPACE, (uintptr_t)address, size);
}
