#include <memory/user_copy.h>

#include <stdint.h>
#include <arch/memory/layout.h>
#include <common/memory.h>
#include <memory/memory_range.h>
#include <memory/pmm.h>
#include <proc/task.h>

// Find where the kernel can access a user address, up to the end of the page. This goes
// through the kernel's own mapping, so it has to check what the processor otherwise
// would. Returns NULL if the process may not. Call with the space's lock held, which
// keeps other threads from unmapping and freeing the memory.
static void* find_user(struct user_space* space, virt_addr_t user,
                       unsigned permissions) {
  phys_addr_t phys;
  unsigned mapped;
  if (space->closed ||
      arch_paging_query(space->vmm.root_phys, user, &phys, &mapped) !=
          PAGING_OK ||
      (mapped & permissions) != permissions || !memory_range_is_ram(phys)) {
    return NULL;
  }
  return (void*)arch_phys_to_virt(phys);
}

// Copies from `from` or to `to`, or neither to only check.
static bool access_user(struct user_space* space, virt_addr_t user, size_t size,
                        unsigned permissions, const uint8_t* from,
                        uint8_t* to) {
  if (size == 0) {
    return true;
  }
  if (user >= USER_STACK_TOP || size > USER_STACK_TOP - user) {
    return false;
  }
  bool irq = spin_lock_irqsave(&space->lock);
  size_t done = 0;
  while (done < size) {
    void* memory = find_user(space, user + done, permissions);
    if (memory == NULL) {
      break;
    }
    size_t part = PMM_FRAME_SIZE - (user + done) % PMM_FRAME_SIZE;
    if (part > size - done) {
      part = size - done;
    }
    if (from != NULL) {
      memory_copy(memory, from + done, part);
    } else if (to != NULL) {
      memory_copy(to + done, memory, part);
    }
    done += part;
  }
  spin_unlock_irqrestore(&space->lock, irq);
  return done == size;
}

bool copy_from_user(struct user_space* space, void* out, virt_addr_t user,
                    size_t size) {
  return access_user(space, user, size, PAGE_USER | PAGE_READ, NULL, out);
}

bool copy_to_user(struct user_space* space, virt_addr_t user, const void* data,
                  size_t size) {
  return access_user(space, user, size, PAGE_USER | PAGE_WRITE, data, NULL);
}

bool load_user_word(struct user_space* space, virt_addr_t user, uint32_t* out) {
  if (user % sizeof(*out) != 0 || user >= USER_STACK_TOP) {
    return false;
  }
  bool irq = spin_lock_irqsave(&space->lock);
  const uint32_t* word = find_user(space, user, PAGE_USER | PAGE_READ);
  if (word != NULL) {
    *out = __atomic_load_n(word, __ATOMIC_RELAXED);
  }
  spin_unlock_irqrestore(&space->lock, irq);
  return word != NULL;
}

bool user_is_writable(struct user_space* space, virt_addr_t user, size_t size) {
  return access_user(space, user, size, PAGE_USER | PAGE_WRITE, NULL, NULL);
}
