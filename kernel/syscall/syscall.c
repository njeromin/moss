#include <syscall/syscall.h>

#include <stddef.h>
#include <stdint.h>
#include <arch/memory/layout.h>
#include <arch/memory/paging.h>
#include <asm/paging_info.h>
#include <asm/trap_layout.h>
#include <common/memory.h>
#include <common/syscall.h>
#include <core/console.h>
#include <dma/dma.h>
#include <ipc/channel.h>
#include <ipc/notification.h>
#include <irq/irq.h>
#include <memory/memory_range.h>
#include <memory/pmm.h>
#include <memory/vmm.h>
#include <pci/host_bridge.h>
#include <proc/capabilities.h>
#include <proc/process.h>
#include <proc/task.h>
#include <sched/sched.h>

#define _CONSOLE_LOG_SUBJECT "syscall"

_Static_assert(FRAME_SIZE == PMM_FRAME_SIZE && FRAME_SIZE == PAGE_SIZE,
               "Userspace and the kernel must agree on the frame size");

// Copy user memory without trusting the address. Fails on unmapped pages.
static bool copy_from_user(const struct process* proc, void* out,
                           virt_addr_t user, size_t size) {
  if (user < PAGE_SIZE || user >= USER_STACK_TOP ||
      size > USER_STACK_TOP - user) {
    return false;
  }
  size_t done = 0;
  while (done < size) {
    phys_addr_t phys;
    if (vmm_translate(&proc->memory_space, user + done, &phys) != VMM_OK ||
        !memory_range_is_ram(phys)) {
      return false;
    }
    size_t chunk = PAGE_SIZE - ((user + done) & PAGE_MASK);
    if (chunk > size - done) {
      chunk = size - done;
    }
    memory_copy((uint8_t*)out + done, (const void*)arch_phys_to_virt(phys),
                chunk);
    done += chunk;
  }
  return true;
}

static int from_dma_result(enum dma_result result) {
  switch (result) {
    case DMA_OK:
      return SYS_OK;
    case DMA_ERROR_NO_MEMORY:
      return SYS_ERR_NO_MEM;
    case DMA_ERROR_BUSY:
      return SYS_ERR_BUSY;
    case DMA_ERROR_UNSUPPORTED:
      return SYS_ERR_UNSUPPORTED;
    default:
      return SYS_ERR_INVALID_ARG;
  }
}

// Free the buffer of a capability which was taken from slot. On failure the
// capability is put back, so that the buffer is at least freed with the process.
static int free_dma_buffer(struct process* proc, cap_ptr_t slot,
                           const struct capability* cap) {
  struct dma_buffer* buffer = cap->object;
  int result = SYS_OK;
  if (vmm_unmap(&proc->memory_space, (virt_addr_t)cap->badge,
                dma_buffer_allocation_size(buffer)) != VMM_OK) {
    result = SYS_ERR_INVALID_ARG;
  } else if (dma_free_coherent(buffer) != DMA_OK) {
    result = SYS_ERR_BUSY;
  }
  if (result != SYS_OK) {
    cap_table_insert(&proc->capabilities, slot, cap, NULL);
  }
  return result;
}

static int dma_buffer_info(struct capability_table* table, cap_ptr_t slot,
                           dma_addr_t* device_addr) {
  if (slot >= table->capacity) {
    return SYS_ERR_INVALID_CAP;
  }
  // Buffers are not reference counted. Holding the lock keeps another thread
  // from taking the capability and freeing the buffer.
  int result = SYS_OK;
  bool irq = spin_lock_irqsave(&table->lock);
  const struct capability* cap = &table->slots[slot];
  if (cap->type != CAP_TYPE_DMA_BUFFER) {
    result = SYS_ERR_INVALID_CAP;
  } else if (!(cap->rights & CAP_RIGHT_READ)) {
    result = SYS_ERR_RIGHTS;
  } else {
    *device_addr = dma_buffer_device_addr(cap->object);
  }
  spin_unlock_irqrestore(&table->lock, irq);
  return result;
}

// Return capabilities which were taken for a message that was not sent.
static void restore_caps(struct capability_table* table, const cap_ptr_t* slots,
                         const struct capability* caps, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    // Another thread may have filled the slot.
    if (cap_table_insert(table, slots[i], &caps[i], NULL) != SYS_OK) {
      cap_release(&caps[i]);
    }
  }
}

void syscall_handler(size_t syscall_num,
                     const trap_register_t args[TRAP_ARG_REGISTER_COUNT],
                     trap_register_t* ret0, trap_register_t* ret1) {
  if (ret0 != NULL) {
    *ret0 = (trap_register_t)SYS_OK;
  }
  if (ret1 != NULL) {
    *ret1 = 0;
  }

  struct task* current = sched_current_task();
  struct process* caller_proc = (current != NULL) ? current->process : NULL;
  struct capability_table* cnode =
      (caller_proc != NULL) ? &caller_proc->capabilities : NULL;

  switch (syscall_num) {
    case SYSCALL_YIELD:
      {
        sched_preempt();
        break;
      }

    case SYSCALL_EXIT:
      {
        console_log(_CONSOLE_LOG_SUBJECT, "Process exited with status %d.\n",
                    (int)args[0]);
        sched_exit((int)args[0]);
        break;
      }

    case SYSCALL_DEBUG_LOG:
      {
        size_t length = (size_t)args[1];
        char text[DEBUG_LOG_MAX_BYTES + 1];
        if (caller_proc == NULL || length > DEBUG_LOG_MAX_BYTES ||
            !copy_from_user(caller_proc, text, (virt_addr_t)args[0], length)) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }
        // Keep processes from forging other log lines or terminal sequences.
        for (size_t i = 0; i < length; ++i) {
          if (text[i] < ' ' || text[i] > '~') {
            text[i] = '?';
          }
        }
        text[length] = '\0';
        console_write("[process %zu] %s\n", caller_proc->pid, text);
        break;
      }

    case SYSCALL_MEMORY_RANGE_INFO:
      {
        struct capability cap;
        int lookup_res =
            cnode == NULL
                ? SYS_ERR_INVALID_ARG
                : cap_table_lookup(cnode, (cap_ptr_t)args[0],
                                   CAP_TYPE_MEMORY_RANGE, CAP_RIGHT_READ, &cap);
        if (lookup_res != SYS_OK) {
          *ret0 = (trap_register_t)lookup_res;
          break;
        }
        struct memory_range range = memory_range_from_cap(&cap);
        if (args[1] == MEMORY_RANGE_SIZE) {
          *ret1 = (trap_register_t)range.size;
        } else if (args[1] == MEMORY_RANGE_PAGE_OFFSET) {
          *ret1 = (trap_register_t)(range.phys & PAGE_MASK);
        } else if (args[1] == MEMORY_RANGE_DEVICE_ADDRESS &&
                   memory_range_is_device(range)) {
          *ret1 = (trap_register_t)range.phys;
        } else {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
        }
        break;
      }

    case SYSCALL_MEMORY_RANGE_SLICE:
      {
        struct capability cap;
        int result =
            cnode == NULL
                ? SYS_ERR_INVALID_ARG
                : cap_table_lookup(cnode, (cap_ptr_t)args[0],
                                   CAP_TYPE_MEMORY_RANGE, CAP_RIGHT_READ, &cap);
        struct memory_range slice;
        if (result == SYS_OK &&
            !memory_range_slice(memory_range_from_cap(&cap), (size_t)args[1],
                                (size_t)args[2], &slice)) {
          result = SYS_ERR_INVALID_ARG;
        }
        cap_ptr_t assigned_slot = 0;
        if (result == SYS_OK) {
          cap = memory_range_to_cap(slice, cap.rights);
          result = cap_table_insert(cnode, (cap_ptr_t)args[3], &cap,
                                    &assigned_slot);
        }
        *ret0 = (trap_register_t)result;
        if (ret1 != NULL) {
          *ret1 = (trap_register_t)assigned_slot;
        }
        break;
      }

    case SYSCALL_FRAME_ALLOC:
      {
        if (cnode == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        size_t count = (size_t)args[0];
        cap_ptr_t out_slot = (cap_ptr_t)args[1];

        if (count == 0) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        uintptr_t phys = 0;
        if (pmm_alloc(count, &phys) != PMM_OK) {
          *ret0 = (trap_register_t)SYS_ERR_NO_MEM;
          break;
        }

        // Zero physical memory frames
        void* kvirt = (void*)arch_phys_to_virt(phys);
        memory_set(kvirt, 0, count * PMM_FRAME_SIZE);

        struct capability cap = {
            .type = CAP_TYPE_FRAME,
            .rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_GRANT,
            .badge = count,
            .object = (void*)phys,
        };

        cap_ptr_t assigned_slot = 0;
        int ins_res = cap_table_insert(cnode, out_slot, &cap, &assigned_slot);
        if (ins_res != SYS_OK) {
          pmm_free(phys, count);
          *ret0 = (trap_register_t)ins_res;
          break;
        }

        *ret0 = (trap_register_t)SYS_OK;
        if (ret1 != NULL) {
          *ret1 = (trap_register_t)assigned_slot;
        }
        break;
      }

    case SYSCALL_FRAME_FREE:
      {
        if (cnode == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        cap_ptr_t frame_slot = (cap_ptr_t)args[0];
        struct capability cap_frame;
        int lookup_res = cap_table_lookup(cnode, frame_slot, CAP_TYPE_FRAME,
                                          CAP_RIGHT_WRITE, &cap_frame);
        if (lookup_res != SYS_OK) {
          *ret0 = (trap_register_t)lookup_res;
          break;
        }

        phys_addr_t phys = (phys_addr_t)(uintptr_t)cap_frame.object;
        size_t count = (size_t)cap_frame.badge;

        cap_table_delete(cnode, frame_slot);
        pmm_free(phys, count);

        *ret0 = (trap_register_t)SYS_OK;
        break;
      }

    case SYSCALL_DMA_BUFFER_ALLOC:
      {
        if (cnode == NULL || caller_proc == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        cap_ptr_t context_slot = (cap_ptr_t)args[0];
        size_t size = (size_t)args[1];
        size_t alignment = (size_t)args[2];
        virt_addr_t user_vaddr = (virt_addr_t)args[3];
        cap_ptr_t out_slot = (cap_ptr_t)args[4];

        if (size == 0 || size > SIZE_MAX - (PAGE_SIZE - 1) ||
            (user_vaddr & PAGE_MASK) != 0 || user_vaddr < PAGE_SIZE ||
            user_vaddr >= USER_STACK_TOP) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        size_t map_size = (size + PAGE_SIZE - 1) & ~(size_t)PAGE_MASK;
        if (map_size > USER_STACK_TOP - user_vaddr) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        struct capability cap_context;
        int lookup_res = cap_table_acquire(cnode, context_slot,
                                           CAP_TYPE_DMA_CONTEXT,
                                           CAP_RIGHT_WRITE, &cap_context);
        if (lookup_res != SYS_OK) {
          *ret0 = (trap_register_t)lookup_res;
          break;
        }

        struct dma_buffer* buffer = NULL;
        enum dma_result dma_res = dma_alloc_coherent(
            (struct dma_ctx*)cap_context.object, size, alignment, &buffer);
        // The buffer now keeps the context alive.
        cap_release(&cap_context);
        if (dma_res != DMA_OK) {
          *ret0 = (trap_register_t)from_dma_result(dma_res);
          break;
        }

        if (vmm_map(&caller_proc->memory_space, user_vaddr,
                    dma_buffer_phys_addr(buffer), map_size,
                    PAGE_USER | PAGE_READ | PAGE_WRITE) != VMM_OK) {
          dma_free_coherent(buffer);
          *ret0 = (trap_register_t)SYS_ERR_ALREADY_MAPPED;
          break;
        }

        struct capability cap_buffer = {
            .type = CAP_TYPE_DMA_BUFFER,
            .rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE,
            .badge = user_vaddr,
            .object = buffer,
        };
        cap_ptr_t assigned_slot = 0;
        int insert_res =
            cap_table_insert(cnode, out_slot, &cap_buffer, &assigned_slot);
        if (insert_res != SYS_OK) {
          // Another thread may have unmapped part of it. Then leak the buffer
          // instead of freeing memory which the process can still reach.
          if (vmm_unmap(&caller_proc->memory_space, user_vaddr, map_size) ==
              VMM_OK) {
            dma_free_coherent(buffer);
          }
          *ret0 = (trap_register_t)insert_res;
          break;
        }

        *ret0 = (trap_register_t)SYS_OK;
        if (ret1 != NULL) {
          *ret1 = (trap_register_t)assigned_slot;
        }
        break;
      }

    case SYSCALL_DMA_BUFFER_FREE:
      {
        if (cnode == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        cap_ptr_t slot = (cap_ptr_t)args[0];
        struct capability cap;
        int result = cap_table_take(cnode, slot, CAP_TYPE_DMA_BUFFER,
                                    CAP_RIGHT_WRITE, &cap);
        if (result == SYS_OK) {
          result = free_dma_buffer(caller_proc, slot, &cap);
        }
        *ret0 = (trap_register_t)result;
        break;
      }

    case SYSCALL_DMA_BUFFER_INFO:
      {
        if (cnode == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        dma_addr_t device_addr = 0;
        *ret0 = (trap_register_t)dma_buffer_info(cnode, (cap_ptr_t)args[0],
                                                 &device_addr);
        if (ret1 != NULL) {
          *ret1 = (trap_register_t)device_addr;
        }
        break;
      }

    case SYSCALL_DMA_CONTEXT_CREATE:
      {
        size_t requester_id = (size_t)args[1];
        size_t address_bits = (size_t)args[2];
        if (cnode == NULL || requester_id > UINT16_MAX || address_bits == 0 ||
            address_bits > 64) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        struct capability cap_bridge;
        int result =
            cap_table_lookup(cnode, (cap_ptr_t)args[0], CAP_TYPE_PCI_HOST_BRIDGE,
                             CAP_RIGHT_WRITE, &cap_bridge);
        if (result != SYS_OK) {
          *ret0 = (trap_register_t)result;
          break;
        }

        struct dma_ctx* ctx;
        result = from_dma_result(
            pci_create_dma_ctx(cap_bridge.object, (uint16_t)requester_id,
                               UINT64_MAX >> (64 - address_bits), &ctx));
        if (result != SYS_OK) {
          *ret0 = (trap_register_t)result;
          break;
        }

        struct capability cap = {
            .type = CAP_TYPE_DMA_CONTEXT,
            .rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_GRANT,
            .object = ctx,
        };
        cap_ptr_t assigned_slot = 0;
        result =
            cap_table_insert(cnode, (cap_ptr_t)args[3], &cap, &assigned_slot);
        if (result != SYS_OK) {
          cap_release(&cap);
        }
        *ret0 = (trap_register_t)result;
        if (ret1 != NULL) {
          *ret1 = (trap_register_t)assigned_slot;
        }
        break;
      }

    case SYSCALL_VSPACE_CREATE:
      {
        if (cnode == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        cap_ptr_t out_slot = (cap_ptr_t)args[0];
        struct process* child_proc = process_create();
        if (child_proc == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_NO_MEM;
          break;
        }

        struct capability cap_vspace = {
            .type = CAP_TYPE_VSPACE,
            .rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_GRANT,
            .badge = child_proc->pid,
            .object = child_proc,
        };

        cap_ptr_t assigned_slot = 0;
        int ins_res =
            cap_table_insert(cnode, out_slot, &cap_vspace, &assigned_slot);
        if (ins_res != SYS_OK) {
          process_destroy(child_proc);
          *ret0 = (trap_register_t)ins_res;
          break;
        }

        *ret0 = (trap_register_t)SYS_OK;
        if (ret1 != NULL) {
          *ret1 = (trap_register_t)assigned_slot;
        }
        break;
      }

    case SYSCALL_VSPACE_DESTROY:
      {
        if (cnode == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        cap_ptr_t vspace_slot = (cap_ptr_t)args[0];
        struct capability cap_vspace;
        int lookup_res = cap_table_lookup(cnode, vspace_slot, CAP_TYPE_VSPACE,
                                          CAP_RIGHT_WRITE, &cap_vspace);
        if (lookup_res != SYS_OK) {
          *ret0 = (trap_register_t)lookup_res;
          break;
        }

        struct process* target_proc = (struct process*)cap_vspace.object;
        if (target_proc == caller_proc) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        cap_table_delete(cnode, vspace_slot);
        process_destroy(target_proc);

        *ret0 = (trap_register_t)SYS_OK;
        break;
      }

    case SYSCALL_VSPACE_MAP:
      {
        if (cnode == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        cap_ptr_t vspace_slot = (cap_ptr_t)args[0];
        cap_ptr_t frame_slot = (cap_ptr_t)args[1];
        virt_addr_t vaddr = (virt_addr_t)args[2];
        uint32_t perms = (uint32_t)args[3];

        struct capability cap_vspace;
        int vspace_res = cap_table_lookup(cnode, vspace_slot, CAP_TYPE_VSPACE,
                                          CAP_RIGHT_WRITE, &cap_vspace);
        if (vspace_res != SYS_OK) {
          *ret0 = (trap_register_t)vspace_res;
          break;
        }
        struct process* target_proc = (struct process*)cap_vspace.object;

        struct capability cap_frame;
        int frame_res = cap_table_lookup(cnode, frame_slot, CAP_TYPE_NONE,
                                         CAP_RIGHT_READ, &cap_frame);
        if (frame_res != SYS_OK) {
          *ret0 = (trap_register_t)frame_res;
          break;
        }

        phys_addr_t phys;
        size_t map_size;
        if (cap_frame.type == CAP_TYPE_FRAME) {
          phys = (phys_addr_t)(uintptr_t)cap_frame.object;
          map_size = (size_t)cap_frame.badge * PMM_FRAME_SIZE;
        } else if (cap_frame.type == CAP_TYPE_MEMORY_RANGE) {
          struct memory_range range = memory_range_from_cap(&cap_frame);
          phys = memory_range_first_page(range);
          map_size = memory_range_mapped_size(range);
          if (perms & PAGE_EXEC) {
            *ret0 = (trap_register_t)SYS_ERR_RIGHTS;
            break;
          }
        } else {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_CAP;
          break;
        }

        if ((vaddr & PAGE_MASK) != 0 || vaddr < PAGE_SIZE ||
            vaddr >= USER_STACK_TOP || map_size > USER_STACK_TOP - vaddr) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        uint8_t flags = PAGE_USER;
        if (perms & PAGE_READ) {
          flags |= PAGE_READ;
        }
        if (perms & PAGE_WRITE) {
          if (!(cap_frame.rights & CAP_RIGHT_WRITE)) {
            *ret0 = (trap_register_t)SYS_ERR_RIGHTS;
            break;
          }
          flags |= PAGE_WRITE | PAGE_READ;
        }
        if (perms & PAGE_EXEC) {
          flags |= PAGE_EXEC;
        }

        if (!(flags & (PAGE_READ | PAGE_EXEC))) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        int map_res =
            vmm_map(&target_proc->memory_space, vaddr, phys, map_size, flags);
        if (map_res != VMM_OK) {
          *ret0 = (trap_register_t)SYS_ERR_ALREADY_MAPPED;
          break;
        }

        *ret0 = (trap_register_t)SYS_OK;
        break;
      }

    case SYSCALL_VSPACE_UNMAP:
      {
        if (cnode == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        cap_ptr_t vspace_slot = (cap_ptr_t)args[0];
        virt_addr_t vaddr = (virt_addr_t)args[1];
        size_t size = (size_t)args[2];

        if ((vaddr & PAGE_MASK) != 0 || (size & PAGE_MASK) != 0 || size == 0 ||
            vaddr < PAGE_SIZE || vaddr >= USER_STACK_TOP ||
            size > USER_STACK_TOP - vaddr) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        struct capability cap_vspace;
        int vspace_res = cap_table_lookup(cnode, vspace_slot, CAP_TYPE_VSPACE,
                                          CAP_RIGHT_WRITE, &cap_vspace);
        if (vspace_res != SYS_OK) {
          *ret0 = (trap_register_t)vspace_res;
          break;
        }
        struct process* target_proc = (struct process*)cap_vspace.object;

        int unmap_res = vmm_unmap(&target_proc->memory_space, vaddr, size);
        *ret0 = (unmap_res == VMM_OK) ? (trap_register_t)SYS_OK
                                      : (trap_register_t)SYS_ERR_INVALID_ARG;
        break;
      }

    case SYSCALL_TASK_CREATE:
      {
        if (cnode == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        cap_ptr_t vspace_slot = (cap_ptr_t)args[0];
        uintptr_t entry_point = (uintptr_t)args[1];
        uintptr_t arg0 = (uintptr_t)args[2];
        cap_ptr_t out_slot = (cap_ptr_t)args[3];

        if (entry_point == 0 || entry_point >= USER_STACK_TOP) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        struct capability cap_vspace;
        int vspace_res = cap_table_lookup(cnode, vspace_slot, CAP_TYPE_VSPACE,
                                          CAP_RIGHT_WRITE, &cap_vspace);
        if (vspace_res != SYS_OK) {
          *ret0 = (trap_register_t)vspace_res;
          break;
        }
        struct process* target_proc = (struct process*)cap_vspace.object;

        struct task* task = task_create(target_proc, entry_point, arg0);
        if (task == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_NO_MEM;
          break;
        }

        struct capability cap_task = {
            .type = CAP_TYPE_TASK,
            .rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_CALL |
                      CAP_RIGHT_GRANT,
            .badge = task->tid,
            .object = task,
        };

        cap_ptr_t assigned_slot = 0;
        int ins_res =
            cap_table_insert(cnode, out_slot, &cap_task, &assigned_slot);
        if (ins_res != SYS_OK) {
          task_destroy(task);
          *ret0 = (trap_register_t)ins_res;
          break;
        }

        *ret0 = (trap_register_t)SYS_OK;
        if (ret1 != NULL) {
          *ret1 = (trap_register_t)assigned_slot;
        }
        break;
      }

    case SYSCALL_TASK_CONFIGURE:
      {
        if (cnode == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        cap_ptr_t task_slot = (cap_ptr_t)args[0];
        uintptr_t pc = (uintptr_t)args[1];
        uintptr_t sp = (uintptr_t)args[2];
        uintptr_t a0 = (uintptr_t)args[3];

        struct capability cap_task;
        int lookup_res = cap_table_lookup(cnode, task_slot, CAP_TYPE_TASK,
                                          CAP_RIGHT_WRITE, &cap_task);
        if (lookup_res != SYS_OK) {
          *ret0 = (trap_register_t)lookup_res;
          break;
        }
        struct task* target_task = (struct task*)cap_task.object;

        if (target_task->trap_frame == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        if (pc != 0) {
          if (pc >= USER_STACK_TOP) {
            *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
            break;
          }
          target_task->trap_frame->sepc = pc;
        }

        if (sp != 0) {
          if (sp >= USER_STACK_TOP) {
            *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
            break;
          }
          target_task->trap_frame->sp = sp;
        }

        target_task->trap_frame->a0 = a0;
        *ret0 = (trap_register_t)SYS_OK;
        break;
      }

    case SYSCALL_TASK_START:
      {
        if (cnode == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        cap_ptr_t task_slot = (cap_ptr_t)args[0];
        uint8_t priority = (uint8_t)args[1];

        struct capability cap_task;
        int lookup_res = cap_table_lookup(cnode, task_slot, CAP_TYPE_TASK,
                                          CAP_RIGHT_WRITE, &cap_task);
        if (lookup_res != SYS_OK) {
          *ret0 = (trap_register_t)lookup_res;
          break;
        }
        struct task* target_task = (struct task*)cap_task.object;

        // Scheduling a task twice would run it on two CPUs at once.
        enum task_state expected = TASK_STATE_NEW;
        if (!__atomic_compare_exchange_n(&target_task->state, &expected,
                                         TASK_STATE_READY, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }
        if (priority > 0) {
          target_task->priority = priority;
        }

        sched_schedule(target_task);
        *ret0 = (trap_register_t)SYS_OK;
        break;
      }

    case SYSCALL_TASK_SUSPEND:
      {
        if (cnode == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        cap_ptr_t task_slot = (cap_ptr_t)args[0];
        struct capability cap_task;
        int lookup_res = cap_table_lookup(cnode, task_slot, CAP_TYPE_TASK,
                                          CAP_RIGHT_WRITE, &cap_task);
        if (lookup_res != SYS_OK) {
          *ret0 = (trap_register_t)lookup_res;
          break;
        }
        struct task* target_task = (struct task*)cap_task.object;

        if (target_task == current) {
          sched_preempt();
        } else {
          target_task->state = TASK_STATE_DEAD;
        }

        *ret0 = (trap_register_t)SYS_OK;
        break;
      }

    case SYSCALL_CHANNEL_CREATE:
      {
        if (cnode == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        cap_ptr_t out_slot_a = (cap_ptr_t)args[1];
        cap_ptr_t out_slot_b = (cap_ptr_t)args[2];

        struct channel_endpoint* ep0 = NULL;
        struct channel_endpoint* ep1 = NULL;
        int err = channel_create_pair(&ep0, &ep1);
        if (err != SYS_OK) {
          *ret0 = (trap_register_t)err;
          break;
        }

        struct capability cap0 = {
            .type = CAP_TYPE_CHANNEL,
            .rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_GRANT,
            .badge = 0,
            .object = ep0,
        };

        struct capability cap1 = {
            .type = CAP_TYPE_CHANNEL,
            .rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_GRANT,
            .badge = 0,
            .object = ep1,
        };

        cap_ptr_t assigned_a = 0;
        int ins_a = cap_table_insert(cnode, out_slot_a, &cap0, &assigned_a);
        if (ins_a != SYS_OK) {
          channel_endpoint_release(ep0);
          channel_endpoint_release(ep1);
          *ret0 = (trap_register_t)ins_a;
          break;
        }

        cap_ptr_t assigned_b = 0;
        int ins_b = cap_table_insert(cnode, out_slot_b, &cap1, &assigned_b);
        if (ins_b != SYS_OK) {
          // Another thread may already have taken the first capability.
          if (cap_table_take(cnode, assigned_a, CAP_TYPE_CHANNEL, 0, &cap0) ==
              SYS_OK) {
            cap_release(&cap0);
          }
          channel_endpoint_release(ep1);
          *ret0 = (trap_register_t)ins_b;
          break;
        }

        *ret0 = (trap_register_t)SYS_OK;
        if (ret1 != NULL) {
          *ret1 = ((trap_register_t)assigned_a) |
                  (((trap_register_t)assigned_b) << 32);
        }
        break;
      }

    case SYSCALL_CHANNEL_WRITE:
      {
        if (cnode == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        cap_ptr_t channel_slot = (cap_ptr_t)args[0];
        virt_addr_t user_data = (virt_addr_t)args[1];
        size_t data_len = (size_t)args[2];
        virt_addr_t user_caps = (virt_addr_t)args[3];
        size_t num_caps = (size_t)args[4];

        if (data_len > CHANNEL_MAX_MESSAGE_BYTES ||
            num_caps > CHANNEL_MAX_MESSAGE_CAPS) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        if (data_len > 0) {
          if (user_data >= USER_STACK_TOP ||
              user_data + data_len > USER_STACK_TOP) {
            *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
            break;
          }
        }

        if (num_caps > 0) {
          if (user_caps >= USER_STACK_TOP ||
              user_caps + num_caps * sizeof(cap_ptr_t) > USER_STACK_TOP) {
            *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
            break;
          }
        }

        struct capability cap_channel;
        int lookup_res = cap_table_acquire(cnode, channel_slot, CAP_TYPE_CHANNEL,
                                          CAP_RIGHT_WRITE, &cap_channel);
        if (lookup_res != SYS_OK) {
          *ret0 = (trap_register_t)lookup_res;
          break;
        }

        // Take each capability out of its slot, reading the slot numbers once, so
        // that none can be sent twice.
        struct capability transferred[CHANNEL_MAX_MESSAGE_CAPS];
        cap_ptr_t slots[CHANNEL_MAX_MESSAGE_CAPS];
        const volatile cap_ptr_t* user_slots =
            (const volatile cap_ptr_t*)user_caps;
        int result = SYS_OK;
        size_t taken = 0;
        while (taken < num_caps) {
          slots[taken] = user_slots[taken];
          result = cap_table_take(cnode, slots[taken], CAP_TYPE_NONE,
                                  CAP_RIGHT_GRANT, &transferred[taken]);
          if (result != SYS_OK) {
            break;
          }
          ++taken;
        }

        if (result == SYS_OK) {
          struct channel_endpoint* ep =
              (struct channel_endpoint*)cap_channel.object;
          result = channel_write(ep, (const void*)user_data, data_len,
                                 transferred, num_caps);
        }
        if (result != SYS_OK) {
          restore_caps(cnode, slots, transferred, taken);
        }
        cap_release(&cap_channel);
        *ret0 = (trap_register_t)result;
        break;
      }

    case SYSCALL_CHANNEL_READ:
      {
        if (cnode == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        cap_ptr_t channel_slot = (cap_ptr_t)args[0];
        virt_addr_t user_buf = (virt_addr_t)args[1];
        size_t max_buf_len = (size_t)args[2];
        virt_addr_t user_caps_out = (virt_addr_t)args[3];
        size_t max_caps = (size_t)args[4];

        if (max_buf_len > 0) {
          if (user_buf >= USER_STACK_TOP ||
              user_buf + max_buf_len > USER_STACK_TOP) {
            *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
            break;
          }
        }

        if (max_caps > 0) {
          if (user_caps_out >= USER_STACK_TOP ||
              user_caps_out + max_caps * sizeof(cap_ptr_t) > USER_STACK_TOP) {
            *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
            break;
          }
        }

        struct capability cap_channel;
        int lookup_res = cap_table_acquire(cnode, channel_slot, CAP_TYPE_CHANNEL,
                                          CAP_RIGHT_READ, &cap_channel);
        if (lookup_res != SYS_OK) {
          *ret0 = (trap_register_t)lookup_res;
          break;
        }

        struct channel_endpoint* ep =
            (struct channel_endpoint*)cap_channel.object;

        struct capability received_caps[CHANNEL_MAX_MESSAGE_CAPS];
        size_t actual_len = 0;
        size_t actual_caps = 0;

        int read_res = channel_read(ep, (void*)user_buf, max_buf_len,
                                    &actual_len, received_caps, max_caps,
                                    &actual_caps);
        cap_release(&cap_channel);
        if (read_res != SYS_OK) {
          *ret0 = (trap_register_t)read_res;
          if (ret1 != NULL) {
            *ret1 =
                (trap_register_t)(actual_len | (((uint64_t)actual_caps) << 32));
          }
          break;
        }

        cap_ptr_t* out_slots = (cap_ptr_t*)user_caps_out;
        for (size_t i = 0; i < actual_caps; i++) {
          cap_ptr_t assigned = 0;
          int ins_res =
              cap_table_insert(cnode, CAP_SLOT_ANY, &received_caps[i],
                               &assigned);
          if (ins_res != SYS_OK) {
            cap_release(&received_caps[i]);
          } else if (out_slots != NULL) {
            out_slots[i] = assigned;
          }
        }

        *ret0 = (trap_register_t)SYS_OK;
        if (ret1 != NULL) {
          *ret1 =
              (trap_register_t)(actual_len | (((uint64_t)actual_caps) << 32));
        }
        break;
      }

    case SYSCALL_OBJECT_WAIT_ONE:
      {
        if (cnode == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        cap_ptr_t obj_slot = (cap_ptr_t)args[0];
        uint32_t signals = (uint32_t)args[1];
        uint64_t timeout_ns = (uint64_t)args[2];

        struct capability cap;
        int lookup_res =
            cap_table_acquire(cnode, obj_slot, CAP_TYPE_CHANNEL,
                             CAP_RIGHT_READ, &cap);
        if (lookup_res != SYS_OK) {
          *ret0 = (trap_register_t)lookup_res;
          break;
        }

        struct channel_endpoint* ep = (struct channel_endpoint*)cap.object;
        uint32_t observed = 0;
        int wait_res =
            channel_wait_one(ep, signals, timeout_ns, &observed);
        cap_release(&cap);
        *ret0 = (trap_register_t)wait_res;
        if (ret1 != NULL) {
          *ret1 = (trap_register_t)observed;
        }
        break;
      }

    case SYSCALL_CHANNEL_BIND:
      {
        uint32_t signals = (uint32_t)args[1];
        cap_ptr_t notification_slot = (cap_ptr_t)args[2];
        uint64_t bits = (uint64_t)args[3];
        bool unbind = notification_slot == CAP_SLOT_NULL;
        if (!unbind && (signals == 0 || bits == 0)) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        struct capability cap_channel;
        int result = cap_table_acquire(cnode, (cap_ptr_t)args[0],
                                       CAP_TYPE_CHANNEL, CAP_RIGHT_READ,
                                       &cap_channel);
        if (result != SYS_OK) {
          *ret0 = (trap_register_t)result;
          break;
        }
        if (unbind) {
          channel_bind(cap_channel.object, 0, NULL, 0);
        } else {
          struct capability cap;
          result = cap_table_acquire(cnode, notification_slot,
                                     CAP_TYPE_NOTIFICATION, CAP_RIGHT_WRITE,
                                     &cap);
          if (result == SYS_OK) {
            channel_bind(cap_channel.object, signals, cap.object, bits);
            cap_release(&cap);
          }
        }
        cap_release(&cap_channel);
        *ret0 = (trap_register_t)result;
        break;
      }

    case SYSCALL_NOTIFICATION_CREATE:
      {
        struct notification* notification;
        int result = cnode == NULL ? SYS_ERR_INVALID_ARG
                                   : notification_create(&notification);
        if (result != SYS_OK) {
          *ret0 = (trap_register_t)result;
          break;
        }
        struct capability cap = {
            .type = CAP_TYPE_NOTIFICATION,
            .rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_GRANT,
            .object = notification,
        };
        cap_ptr_t assigned_slot = 0;
        result =
            cap_table_insert(cnode, (cap_ptr_t)args[0], &cap, &assigned_slot);
        if (result != SYS_OK) {
          cap_release(&cap);
        }
        *ret0 = (trap_register_t)result;
        if (ret1 != NULL) {
          *ret1 = (trap_register_t)assigned_slot;
        }
        break;
      }

    case SYSCALL_NOTIFICATION_SIGNAL:
      {
        uint64_t bits = (uint64_t)args[1];
        struct capability cap;
        int result = bits == 0
                         ? SYS_ERR_INVALID_ARG
                         : cap_table_acquire(cnode, (cap_ptr_t)args[0],
                                             CAP_TYPE_NOTIFICATION,
                                             CAP_RIGHT_WRITE, &cap);
        if (result == SYS_OK) {
          notification_signal(cap.object, bits);
          cap_release(&cap);
        }
        *ret0 = (trap_register_t)result;
        break;
      }

    case SYSCALL_NOTIFICATION_WAIT:
      {
        struct capability cap;
        int result =
            cap_table_acquire(cnode, (cap_ptr_t)args[0], CAP_TYPE_NOTIFICATION,
                              CAP_RIGHT_READ, &cap);
        uint64_t bits = 0;
        if (result == SYS_OK) {
          // Does not return here if it blocks.
          result = notification_wait(cap.object, (uint64_t)args[1], &bits);
          cap_release(&cap);
        }
        *ret0 = (trap_register_t)result;
        if (ret1 != NULL) {
          *ret1 = (trap_register_t)bits;
        }
        break;
      }

    case SYSCALL_IRQ_RANGE_SLICE:
      {
        struct capability cap;
        int result = cap_table_lookup(cnode, (cap_ptr_t)args[0],
                                      CAP_TYPE_IRQ_RANGE, CAP_RIGHT_READ, &cap);
        struct irq_range slice;
        if (result == SYS_OK &&
            (args[1] > UINT32_MAX || args[2] > UINT32_MAX ||
             !irq_range_slice(irq_range_from_cap(&cap), (uint32_t)args[1],
                              (uint32_t)args[2], &slice))) {
          result = SYS_ERR_INVALID_ARG;
        }
        cap_ptr_t assigned_slot = 0;
        if (result == SYS_OK) {
          cap = irq_range_to_cap(slice, cap.rights);
          result = cap_table_insert(cnode, (cap_ptr_t)args[3], &cap,
                                    &assigned_slot);
        }
        *ret0 = (trap_register_t)result;
        if (ret1 != NULL) {
          *ret1 = (trap_register_t)assigned_slot;
        }
        break;
      }

    case SYSCALL_IRQ_CREATE:
      {
        struct capability cap;
        int result =
            cap_table_lookup(cnode, (cap_ptr_t)args[0], CAP_TYPE_IRQ_RANGE,
                             CAP_RIGHT_READ | CAP_RIGHT_WRITE, &cap);
        struct irq* irq;
        if (result == SYS_OK) {
          result = args[1] > UINT32_MAX
                       ? SYS_ERR_INVALID_ARG
                       : irq_create(irq_range_from_cap(&cap), (uint32_t)args[1],
                                    &irq);
        }
        cap_ptr_t assigned_slot = 0;
        if (result == SYS_OK) {
          cap = (struct capability){
              .type = CAP_TYPE_IRQ,
              .rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_GRANT,
              .object = irq,
          };
          result =
              cap_table_insert(cnode, (cap_ptr_t)args[2], &cap, &assigned_slot);
          if (result != SYS_OK) {
            cap_release(&cap);
          }
        }
        *ret0 = (trap_register_t)result;
        if (ret1 != NULL) {
          *ret1 = (trap_register_t)assigned_slot;
        }
        break;
      }

    case SYSCALL_IRQ_BIND:
      {
        cap_ptr_t notification_slot = (cap_ptr_t)args[1];
        uint64_t bits = (uint64_t)args[2];
        bool unbind = notification_slot == CAP_SLOT_NULL;
        struct capability cap_irq;
        int result = !unbind && bits == 0
                         ? SYS_ERR_INVALID_ARG
                         : cap_table_acquire(cnode, (cap_ptr_t)args[0],
                                             CAP_TYPE_IRQ, CAP_RIGHT_WRITE,
                                             &cap_irq);
        if (result != SYS_OK) {
          *ret0 = (trap_register_t)result;
          break;
        }
        if (unbind) {
          irq_bind(cap_irq.object, NULL, 0);
        } else {
          struct capability cap;
          result = cap_table_acquire(cnode, notification_slot,
                                     CAP_TYPE_NOTIFICATION, CAP_RIGHT_WRITE,
                                     &cap);
          if (result == SYS_OK) {
            irq_bind(cap_irq.object, cap.object, bits);
            cap_release(&cap);
          }
        }
        cap_release(&cap_irq);
        *ret0 = (trap_register_t)result;
        break;
      }

    case SYSCALL_IRQ_ACK:
      {
        struct capability cap;
        int result = cap_table_acquire(cnode, (cap_ptr_t)args[0], CAP_TYPE_IRQ,
                                       CAP_RIGHT_WRITE, &cap);
        if (result == SYS_OK) {
          result = irq_ack(cap.object);
          cap_release(&cap);
        }
        *ret0 = (trap_register_t)result;
        break;
      }

    case SYSCALL_CNODE_CREATE:
      {
        if (cnode == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        cap_ptr_t vspace_slot = (cap_ptr_t)args[0];
        cap_ptr_t out_slot = (cap_ptr_t)args[1];

        struct capability cap_vspace;
        int lookup_res = cap_table_lookup(cnode, vspace_slot, CAP_TYPE_VSPACE,
                                          CAP_RIGHT_READ, &cap_vspace);
        if (lookup_res != SYS_OK) {
          *ret0 = (trap_register_t)lookup_res;
          break;
        }
        struct process* target_proc = (struct process*)cap_vspace.object;

        struct capability cap_cnode = {
            .type = CAP_TYPE_CNODE,
            .rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_GRANT,
            .badge = target_proc->pid,
            .object = &target_proc->capabilities,
        };

        cap_ptr_t assigned_slot = 0;
        int ins_res =
            cap_table_insert(cnode, out_slot, &cap_cnode, &assigned_slot);
        *ret0 = (trap_register_t)ins_res;
        if (ret1 != NULL) {
          *ret1 = (trap_register_t)assigned_slot;
        }
        break;
      }

    case SYSCALL_CAP_COPY:
      {
        if (cnode == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        cap_ptr_t src_slot = (cap_ptr_t)args[0];
        cap_ptr_t dest_cnode_slot = (cap_ptr_t)args[1];
        cap_ptr_t dest_slot = (cap_ptr_t)args[2];
        uint8_t rights_mask = (uint8_t)args[3];
        uint64_t badge = (uint64_t)args[4];

        struct capability source_cap;
        int source_res = cap_table_lookup(cnode, src_slot, CAP_TYPE_NONE, 0,
                                          &source_cap);
        if (source_res != SYS_OK) {
          *ret0 = (trap_register_t)source_res;
          break;
        }
        if (source_cap.type == CAP_TYPE_DMA_BUFFER) {
          *ret0 = (trap_register_t)SYS_ERR_RIGHTS;
          break;
        }

        struct capability_table* dest_table = cnode;
        if (dest_cnode_slot != 0 && dest_cnode_slot != CAP_SLOT_CNODE) {
          struct capability cap_cnode;
          int cnode_res =
              cap_table_lookup(cnode, dest_cnode_slot, CAP_TYPE_CNODE,
                               CAP_RIGHT_WRITE, &cap_cnode);
          if (cnode_res != SYS_OK) {
            *ret0 = (trap_register_t)cnode_res;
            break;
          }
          dest_table = (struct capability_table*)cap_cnode.object;
        }

        cap_ptr_t assigned_slot = 0;
        int copy_res = cap_table_copy(cnode, src_slot, dest_table, dest_slot,
                                      rights_mask, badge, &assigned_slot);
        *ret0 = (trap_register_t)copy_res;
        if (ret1 != NULL) {
          *ret1 = (trap_register_t)assigned_slot;
        }
        break;
      }

    case SYSCALL_CAP_DELETE:
      {
        if (cnode == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        cap_ptr_t slot = (cap_ptr_t)args[0];
        if (slot >= cnode->capacity) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }
        struct capability cap;
        // Deleting an empty slot succeeds.
        int result = SYS_OK;
        if (cap_table_take(cnode, slot, CAP_TYPE_NONE, 0, &cap) == SYS_OK) {
          if (cap.type == CAP_TYPE_DMA_BUFFER) {
            result = free_dma_buffer(caller_proc, slot, &cap);
          } else {
            cap_release(&cap);
          }
        }
        *ret0 = (trap_register_t)result;
        break;
      }

    default:
      {
        console_log(_CONSOLE_LOG_SUBJECT, "Unexpected syscall number %zu.\n",
                    syscall_num);
        *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
        break;
      }
  }
}
