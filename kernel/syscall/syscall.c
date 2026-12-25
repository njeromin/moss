#include <syscall/syscall.h>

#include <stddef.h>
#include <stdint.h>
#include <arch/cpu.h>
#include <arch/memory/layout.h>
#include <arch/memory/paging.h>
#include <arch/smp.h>
#include <arch/timer.h>
#include <asm/paging_info.h>
#include <asm/trap_layout.h>
#include <common/memory.h>
#include <common/syscall.h>
#include <core/console.h>
#include <memory/budget.h>
#include <memory/frame.h>
#include <memory/memory_range.h>
#include <memory/pmm.h>
#include <memory/user_copy.h>
#include <memory/user_space.h>
#include <memory/vmm.h>
#include <dma/dma.h>
#include <dma/frame.h>
#include <ipc/channel.h>
#include <ipc/futex.h>
#include <ipc/notification.h>
#include <irq/irq.h>
#include <pci/host_bridge.h>
#include <proc/capabilities.h>
#include <proc/process.h>
#include <proc/task.h>
#include <sched/sched.h>
#include <smp/smp.h>

#define _CONSOLE_LOG_SUBJECT "syscall"

_Static_assert(FRAME_SIZE == PMM_FRAME_SIZE && FRAME_SIZE == PAGE_SIZE,
               "Userspace and the kernel must agree on the frame size");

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
        sched_exit((int)args[0]);
        break;
      }

    case SYSCALL_PROCESS_EXIT:
      {
        process_kill(caller_proc, VSPACE_EXITED, (int)args[0]);
        sched_exit((int)args[0]);
        break;
      }

    case SYSCALL_CPU_INFO:
      {
        if (args[0] == CPU_INFO_COUNT) {
          *ret1 = (trap_register_t)smp_cpu_count();
        } else if (args[0] == CPU_INFO_CURRENT) {
          *ret1 = (trap_register_t)arch_cpu_logical_id();
        } else {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
        }
        break;
      }

    case SYSCALL_CLOCK_GET:
      {
        *ret1 = (trap_register_t)arch_timer_get_nanos();
        break;
      }

    case SYSCALL_CLOCK_FREQUENCY:
      {
        *ret1 = (trap_register_t)arch_timer_get_frequency();
        break;
      }

    case SYSCALL_SYSTEM_RESET:
      {
        struct capability cap;
        int err = cap_table_lookup(cnode, (cap_ptr_t)args[0], CAP_TYPE_POWER,
                                   CAP_RIGHT_WRITE, &cap);
        if (err != SYS_OK) {
          *ret0 = (trap_register_t)err;
        } else {
          *ret0 = (trap_register_t)arch_system_reset((uint32_t)args[1]);
        }
        break;
      }

    case SYSCALL_FUTEX_WAIT:
      {
        // Does not return here if it blocks.
        *ret0 = (trap_register_t)futex_wait(
            &caller_proc->futexes, &caller_proc->memory_space,
            (uintptr_t)args[0], (uint32_t)args[1], (uint64_t)args[2]);
        break;
      }

    case SYSCALL_FUTEX_WAKE:
      {
        size_t woken;
        *ret0 = (trap_register_t)futex_wake(
            &caller_proc->futexes, (uintptr_t)args[0], (size_t)args[1], &woken);
        *ret1 = (trap_register_t)woken;
        break;
      }

    case SYSCALL_DEBUG_LOG:
      {
        size_t length = (size_t)args[1];
        char text[DEBUG_LOG_MAX_BYTES + 1];
        if (caller_proc == NULL || length > DEBUG_LOG_MAX_BYTES ||
            !copy_from_user(&caller_proc->memory_space, text,
                            (virt_addr_t)args[0], length)) {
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
        int result = cnode == NULL ? SYS_ERR_INVALID_ARG
                                   : cap_table_lookup(cnode, (cap_ptr_t)args[0],
                                                      CAP_TYPE_MEMORY_RANGE,
                                                      CAP_RIGHT_READ, &cap);
        struct memory_range slice;
        if (result == SYS_OK &&
            !memory_range_slice(memory_range_from_cap(&cap), (size_t)args[1],
                                (size_t)args[2], &slice)) {
          result = SYS_ERR_INVALID_ARG;
        }
        cap_ptr_t assigned_slot = 0;
        if (result == SYS_OK) {
          cap = memory_range_to_cap(slice, cap.rights);
          result =
              cap_table_insert(cnode, (cap_ptr_t)args[3], &cap, &assigned_slot);
        }
        *ret0 = (trap_register_t)result;
        if (ret1 != NULL) {
          *ret1 = (trap_register_t)assigned_slot;
        }
        break;
      }

    case SYSCALL_DEVICE_RANGE_CREATE:
      {
        struct capability cap;
        int result = cnode == NULL ? SYS_ERR_INVALID_ARG
                                   : cap_table_lookup(cnode, (cap_ptr_t)args[0],
                                                      CAP_TYPE_DEVICE_MEMORY,
                                                      CAP_RIGHT_READ, &cap);
        struct memory_range range = {.phys = (phys_addr_t)args[1],
                                     .size = (size_t)args[2]};
        if (result == SYS_OK &&
            (range.phys >= DIRECT_MAP_PHYS_LIMIT ||
             range.size > DIRECT_MAP_PHYS_LIMIT - range.phys ||
             !memory_range_is_device(range))) {
          result = SYS_ERR_INVALID_ARG;
        }
        if (result == SYS_OK && vmm_is_kernel_device(range.phys, range.size)) {
          result = SYS_ERR_BUSY;
        }
        cap_ptr_t assigned_slot = 0;
        if (result == SYS_OK) {
          cap = memory_range_to_cap(range, cap.rights);
          result =
              cap_table_insert(cnode, (cap_ptr_t)args[3], &cap, &assigned_slot);
        }
        *ret0 = (trap_register_t)result;
        *ret1 = (trap_register_t)assigned_slot;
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

        struct frame_object* frame = frame_create(caller_proc->budget, count);
        if (frame == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_NO_MEM;
          break;
        }

        struct frame_view view = {.frame = frame, .size = frame_size(frame)};
        struct capability cap = frame_view_to_cap(
            view, CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_GRANT);

        cap_ptr_t assigned_slot = 0;
        int ins_res = cap_table_insert(cnode, out_slot, &cap, &assigned_slot);
        if (ins_res != SYS_OK) {
          cap_release(&cap);
          *ret0 = (trap_register_t)ins_res;
          break;
        }

        *ret0 = (trap_register_t)SYS_OK;
        if (ret1 != NULL) {
          *ret1 = (trap_register_t)assigned_slot;
        }
        break;
      }

    case SYSCALL_FRAME_INFO:
      {
        struct capability cap;
        int result = cap_table_lookup(cnode, (cap_ptr_t)args[0], CAP_TYPE_FRAME,
                                      CAP_RIGHT_NONE, &cap);
        *ret0 = (trap_register_t)result;
        if (result == SYS_OK && ret1 != NULL) {
          *ret1 = (trap_register_t)frame_view_from_cap(&cap).size;
        }
        break;
      }

    case SYSCALL_FRAME_SLICE:
      {
        struct capability cap;
        int result = cap_table_acquire(cnode, (cap_ptr_t)args[0],
                                       CAP_TYPE_FRAME, CAP_RIGHT_NONE, &cap);
        if (result != SYS_OK) {
          *ret0 = (trap_register_t)result;
          break;
        }
        cap_ptr_t assigned_slot = 0;
        struct frame_view view;
        if (!frame_view_slice(frame_view_from_cap(&cap), (size_t)args[1],
                              (size_t)args[2], &view)) {
          result = SYS_ERR_INVALID_ARG;
        } else {
          // The new capability takes over the reference.
          cap = frame_view_to_cap(view, cap.rights);
          result =
              cap_table_insert(cnode, (cap_ptr_t)args[3], &cap, &assigned_slot);
        }
        if (result != SYS_OK) {
          cap_release(&cap);
        }
        *ret0 = (trap_register_t)result;
        if (ret1 != NULL) {
          *ret1 = (trap_register_t)assigned_slot;
        }
        break;
      }

    case SYSCALL_DMA_MAP:
      {
        uint32_t access = (uint32_t)args[4];
        if (cnode == NULL || access == 0 ||
            (access & ~(PROT_READ | PROT_WRITE)) != 0) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }
        // The device gets no more access than the holder of the frame has.
        uint8_t frame_rights = ((access & PROT_READ) ? CAP_RIGHT_READ : 0) |
                               ((access & PROT_WRITE) ? CAP_RIGHT_WRITE : 0);
        enum dma_direction direction = access == PROT_READ ? DMA_TO_DEVICE
                                       : access == PROT_WRITE
                                           ? DMA_FROM_DEVICE
                                           : DMA_BIDIRECTIONAL;

        struct capability cap_context;
        int result =
            cap_table_acquire(cnode, (cap_ptr_t)args[0], CAP_TYPE_DMA_CONTEXT,
                              CAP_RIGHT_WRITE, &cap_context);
        if (result != SYS_OK) {
          *ret0 = (trap_register_t)result;
          break;
        }
        struct capability cap_frame;
        struct dma_frame* mapping;
        result = cap_table_acquire(cnode, (cap_ptr_t)args[1], CAP_TYPE_FRAME,
                                   frame_rights, &cap_frame);
        if (result == SYS_OK) {
          struct frame_view view;
          if (frame_view_slice(frame_view_from_cap(&cap_frame), (size_t)args[2],
                               (size_t)args[3], &view)) {
            result = from_dma_result(dma_frame_map(caller_proc->budget,
                                                   cap_context.object, view,
                                                   direction, &mapping));
          } else {
            result = SYS_ERR_INVALID_ARG;
          }
          cap_release(&cap_frame);
        }
        // The mapping now keeps the context alive.
        cap_release(&cap_context);

        cap_ptr_t assigned_slot = 0;
        if (result == SYS_OK) {
          struct capability cap = {
              .type = CAP_TYPE_DMA_MAPPING,
              .rights = CAP_RIGHT_READ | CAP_RIGHT_GRANT,
              .object = mapping,
          };
          result =
              cap_table_insert(cnode, (cap_ptr_t)args[5], &cap, &assigned_slot);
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

    case SYSCALL_DMA_MAPPING_INFO:
      {
        struct capability cap;
        int result =
            cap_table_acquire(cnode, (cap_ptr_t)args[0], CAP_TYPE_DMA_MAPPING,
                              CAP_RIGHT_READ, &cap);
        dma_addr_t device_addr = 0;
        if (result == SYS_OK) {
          device_addr = dma_frame_device_addr(cap.object);
          cap_release(&cap);
        }
        *ret0 = (trap_register_t)result;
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
        int result = cap_table_lookup(cnode, (cap_ptr_t)args[0],
                                      CAP_TYPE_PCI_HOST_BRIDGE, CAP_RIGHT_WRITE,
                                      &cap_bridge);
        if (result != SYS_OK) {
          *ret0 = (trap_register_t)result;
          break;
        }

        struct capability cap_payer;
        result = cap_table_acquire(cnode, (cap_ptr_t)args[3], CAP_TYPE_VSPACE,
                                   CAP_RIGHT_WRITE, &cap_payer);
        if (result != SYS_OK) {
          *ret0 = (trap_register_t)result;
          break;
        }

        struct dma_ctx* ctx;
        result = from_dma_result(pci_create_dma_ctx(
            cap_bridge.object, (uint16_t)requester_id,
            UINT64_MAX >> (64 - address_bits),
            ((struct process*)cap_payer.object)->budget, &ctx));
        cap_release(&cap_payer);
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
            cap_table_insert(cnode, (cap_ptr_t)args[4], &cap, &assigned_slot);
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

        size_t reserved = (size_t)args[0];
        size_t limit = (size_t)args[1];
        cap_ptr_t out_slot = (cap_ptr_t)args[2];
        if (reserved > limit) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }
        struct memory_budget* budget =
            memory_budget_create(caller_proc->budget, reserved, limit);
        struct process* child_proc =
            budget != NULL ? process_create(budget) : NULL;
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
          process_release(child_proc);
          *ret0 = (trap_register_t)ins_res;
          break;
        }

        *ret0 = (trap_register_t)SYS_OK;
        if (ret1 != NULL) {
          *ret1 = (trap_register_t)assigned_slot;
        }
        break;
      }

    case SYSCALL_VSPACE_INFO:
      {
        struct capability cap;
        int result =
            cnode == NULL
                ? SYS_ERR_INVALID_ARG
                : cap_table_acquire(cnode, (cap_ptr_t)args[0], CAP_TYPE_VSPACE,
                                    CAP_RIGHT_READ, &cap);
        if (result != SYS_OK) {
          *ret0 = (trap_register_t)result;
          break;
        }
        struct memory_budget_info info =
            memory_budget_get(((struct process*)cap.object)->budget);
        struct process_end end = process_get_end(cap.object);
        cap_release(&cap);
        if (args[1] == VSPACE_MEMORY_USED) {
          *ret1 = (trap_register_t)info.used;
        } else if (args[1] == VSPACE_MEMORY_RESERVED) {
          *ret1 = (trap_register_t)info.reserved;
        } else if (args[1] == VSPACE_MEMORY_LIMIT) {
          *ret1 = (trap_register_t)info.limit;
        } else if (args[1] == VSPACE_MEMORY_AVAILABLE) {
          *ret1 = (trap_register_t)info.available;
        } else if (args[1] == VSPACE_STATE) {
          *ret1 = (trap_register_t)end.state;
        } else if (args[1] == VSPACE_EXIT_STATUS) {
          *ret1 = (trap_register_t)end.status;
        } else {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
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
        int result = cap_table_lookup(cnode, vspace_slot, CAP_TYPE_VSPACE,
                                      CAP_RIGHT_WRITE, &cap_vspace);
        if (result == SYS_OK && cap_vspace.object == caller_proc) {
          result = SYS_ERR_INVALID_ARG;
        }
        if (result == SYS_OK) {
          result = cap_table_take(cnode, vspace_slot, CAP_TYPE_VSPACE,
                                  CAP_RIGHT_WRITE, &cap_vspace);
        }
        if (result == SYS_OK) {
          process_kill(cap_vspace.object, VSPACE_DESTROYED, 0);
          cap_release(&cap_vspace);
        }
        *ret0 = (trap_register_t)result;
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
        size_t offset = (size_t)args[3];
        size_t size = (size_t)args[4];
        uint32_t perms = (uint32_t)args[5];

        struct capability cap_vspace;
        int vspace_res = cap_table_acquire(cnode, vspace_slot, CAP_TYPE_VSPACE,
                                           CAP_RIGHT_WRITE, &cap_vspace);
        if (vspace_res != SYS_OK) {
          *ret0 = (trap_register_t)vspace_res;
          break;
        }
        struct process* target_proc = (struct process*)cap_vspace.object;

        uint8_t flags = PAGE_USER;
        if (perms & PAGE_READ) {
          flags |= PAGE_READ;
        }
        if (perms & PAGE_WRITE) {
          flags |= PAGE_WRITE | PAGE_READ;
        }
        if (perms & PAGE_EXEC) {
          flags |= PAGE_EXEC;
        }
        if (!(flags & (PAGE_READ | PAGE_EXEC))) {
          cap_release(&cap_vspace);
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        // Holding a reference keeps another thread from freeing the frame.
        struct capability cap;
        int result = cap_table_acquire(cnode, frame_slot, CAP_TYPE_NONE,
                                       CAP_RIGHT_READ, &cap);
        if (result != SYS_OK) {
          cap_release(&cap_vspace);
          *ret0 = (trap_register_t)result;
          break;
        }
        struct frame_view view = {0};
        phys_addr_t phys = 0;
        size_t map_size = 0;
        if (cap.type == CAP_TYPE_FRAME) {
          if (frame_view_slice(frame_view_from_cap(&cap), offset, size,
                               &view)) {
            map_size = view.size;
          } else {
            result = SYS_ERR_INVALID_ARG;
          }
        } else if (cap.type == CAP_TYPE_MEMORY_RANGE) {
          // Ranges are mapped as whole pages, even if they are not aligned.
          struct memory_range range = memory_range_from_cap(&cap);
          struct memory_range pages = {
              .phys = memory_range_first_page(range),
              .size = memory_range_mapped_size(range),
          };
          if (size == MAP_TO_END && offset < pages.size) {
            size = pages.size - offset;
          }
          if (memory_range_slice(pages, offset, size, &pages)) {
            phys = pages.phys;
            map_size = pages.size;
          } else {
            result = SYS_ERR_INVALID_ARG;
          }
        } else {
          result = SYS_ERR_INVALID_CAP;
        }

        if (result != SYS_OK) {
          // Nothing to map.
        } else if (vaddr != VADDR_ANY &&
                   ((vaddr & PAGE_MASK) != 0 || vaddr < PAGE_SIZE ||
                    vaddr >= USER_STACK_TOP ||
                    map_size > USER_STACK_TOP - vaddr)) {
          result = SYS_ERR_INVALID_ARG;
        } else if (((flags & PAGE_WRITE) && !(cap.rights & CAP_RIGHT_WRITE)) ||
                   ((flags & PAGE_EXEC) && cap.type != CAP_TYPE_FRAME)) {
          result = SYS_ERR_RIGHTS;
        } else if (cap.type == CAP_TYPE_FRAME) {
          result = user_space_map_frame(&target_proc->memory_space, vaddr, view,
                                        flags, &vaddr);
        } else {
          result = user_space_map_range(&target_proc->memory_space, vaddr, phys,
                                        map_size, flags, &vaddr);
        }
        cap_release(&cap);
        cap_release(&cap_vspace);
        *ret0 = (trap_register_t)result;
        if (result == SYS_OK) {
          *ret1 = (trap_register_t)vaddr;
        }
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
        int vspace_res = cap_table_acquire(cnode, vspace_slot, CAP_TYPE_VSPACE,
                                           CAP_RIGHT_WRITE, &cap_vspace);
        if (vspace_res != SYS_OK) {
          *ret0 = (trap_register_t)vspace_res;
          break;
        }
        struct process* target_proc = (struct process*)cap_vspace.object;

        *ret0 = (trap_register_t)user_space_unmap(&target_proc->memory_space,
                                                  vaddr, size);
        cap_release(&cap_vspace);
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
        int vspace_res = cap_table_acquire(cnode, vspace_slot, CAP_TYPE_VSPACE,
                                           CAP_RIGHT_WRITE, &cap_vspace);
        if (vspace_res != SYS_OK) {
          *ret0 = (trap_register_t)vspace_res;
          break;
        }
        struct process* target_proc = (struct process*)cap_vspace.object;

        struct task* task = task_create(target_proc, entry_point, arg0);
        cap_release(&cap_vspace);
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
          task_release(task);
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
        int lookup_res = cap_table_acquire(cnode, task_slot, CAP_TYPE_TASK,
                                           CAP_RIGHT_WRITE, &cap_task);
        if (lookup_res != SYS_OK) {
          *ret0 = (trap_register_t)lookup_res;
          break;
        }
        struct task* target_task = (struct task*)cap_task.object;

        if (pc >= USER_STACK_TOP || sp >= USER_STACK_TOP) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
        } else {
          if (pc != 0) {
            target_task->trap_frame->sepc = pc;
          }
          if (sp != 0) {
            target_task->trap_frame->sp = sp;
          }
          target_task->trap_frame->a0 = a0;
        }
        cap_release(&cap_task);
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
        int lookup_res = cap_table_acquire(cnode, task_slot, CAP_TYPE_TASK,
                                           CAP_RIGHT_WRITE, &cap_task);
        if (lookup_res != SYS_OK) {
          *ret0 = (trap_register_t)lookup_res;
          break;
        }
        if (!task_start(cap_task.object, priority)) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
        }
        cap_release(&cap_task);
        break;
      }

    case SYSCALL_TASK_SET_AFFINITY:
      {
        struct cpu_set set;
        if (cnode == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }
        if (args[1] == 0) {
          memory_set(&set, 0xff, sizeof(set));
        } else if (!copy_from_user(&caller_proc->memory_space, &set,
                                   (virt_addr_t)args[1], sizeof(set))) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }
        bool any = false;
        for (size_t cpu = 0; cpu < smp_cpu_count() && !any; ++cpu) {
          any = cpu_set_contains(&set, cpu);
        }
        if (!any) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        struct capability cap_task;
        int lookup_res =
            cap_table_acquire(cnode, (cap_ptr_t)args[0], CAP_TYPE_TASK,
                              CAP_RIGHT_WRITE, &cap_task);
        if (lookup_res != SYS_OK) {
          *ret0 = (trap_register_t)lookup_res;
          break;
        }
        sched_set_affinity(cap_task.object, &set);
        cap_release(&cap_task);
        sched_leave_cpu();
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
        int lookup_res = cap_table_acquire(cnode, task_slot, CAP_TYPE_TASK,
                                           CAP_RIGHT_WRITE, &cap_task);
        if (lookup_res != SYS_OK) {
          *ret0 = (trap_register_t)lookup_res;
          break;
        }
        struct task* target_task = (struct task*)cap_task.object;

        if (target_task != current) {
          target_task->state = TASK_STATE_DEAD;
        }
        cap_release(&cap_task);
        if (target_task == current) {
          sched_preempt();
        }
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
        int err = channel_create_pair(caller_proc->budget, &ep0, &ep1);
        if (err != SYS_OK) {
          *ret0 = (trap_register_t)err;
          break;
        }

        struct capability cap0 = {
            .type = CAP_TYPE_CHANNEL,
            .rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_GRANT,
            .object = ep0,
        };

        struct capability cap1 = {
            .type = CAP_TYPE_CHANNEL,
            .rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_GRANT,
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

        // Read the slot numbers once, so that they cannot change after they are
        // checked.
        cap_ptr_t slots[CHANNEL_MAX_MESSAGE_CAPS];
        if (num_caps > CHANNEL_MAX_MESSAGE_CAPS ||
            !copy_from_user(&caller_proc->memory_space, slots, user_caps,
                            num_caps * sizeof(slots[0]))) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        struct capability cap_channel;
        int lookup_res =
            cap_table_acquire(cnode, channel_slot, CAP_TYPE_CHANNEL,
                              CAP_RIGHT_WRITE, &cap_channel);
        if (lookup_res != SYS_OK) {
          *ret0 = (trap_register_t)lookup_res;
          break;
        }

        // Take each capability out of its slot, so that none can be sent twice.
        struct capability transferred[CHANNEL_MAX_MESSAGE_CAPS];
        int result = SYS_OK;
        size_t taken = 0;
        while (taken < num_caps) {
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
          result = channel_write(ep, &caller_proc->memory_space, user_data,
                                 data_len, transferred, num_caps);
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

        if (max_caps > CHANNEL_MAX_MESSAGE_CAPS) {
          max_caps = CHANNEL_MAX_MESSAGE_CAPS;
        }
        // Check this first, since the capabilities have to be put in the caller's
        // table before their slots are known.
        if (!user_is_writable(&caller_proc->memory_space, user_caps_out,
                              max_caps * sizeof(cap_ptr_t))) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        struct capability cap_channel;
        int lookup_res =
            cap_table_acquire(cnode, channel_slot, CAP_TYPE_CHANNEL,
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

        int read_res =
            channel_read(ep, &caller_proc->memory_space, user_buf, max_buf_len,
                         &actual_len, received_caps, max_caps, &actual_caps);
        cap_release(&cap_channel);
        if (read_res != SYS_OK) {
          *ret0 = (trap_register_t)read_res;
          if (ret1 != NULL) {
            *ret1 =
                (trap_register_t)(actual_len | (((uint64_t)actual_caps) << 32));
          }
          break;
        }

        channel_receive_caps(caller_proc, received_caps, actual_caps,
                             user_caps_out);

        *ret0 = (trap_register_t)SYS_OK;
        if (ret1 != NULL) {
          *ret1 =
              (trap_register_t)(actual_len | (((uint64_t)actual_caps) << 32));
        }
        break;
      }

    case SYSCALL_CHANNEL_CALL:
      {
        struct channel_call call;
        cap_ptr_t slots[CHANNEL_MAX_MESSAGE_CAPS];
        if (cnode == NULL ||
            !copy_from_user(&caller_proc->memory_space, &call,
                            (virt_addr_t)args[1], sizeof(call)) ||
            call.request_cap_count > CHANNEL_MAX_MESSAGE_CAPS ||
            !copy_from_user(&caller_proc->memory_space, slots,
                            (virt_addr_t)call.request_caps,
                            call.request_cap_count * sizeof(slots[0]))) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        struct capability cap_channel = {0};
        int result =
            cap_table_acquire(cnode, (cap_ptr_t)args[0], CAP_TYPE_CHANNEL,
                              CAP_RIGHT_READ | CAP_RIGHT_WRITE, &cap_channel);
        if (result != SYS_OK) {
          cap_channel.type = CAP_TYPE_NONE;
        }
        // The caller cannot tell whether a failed call was sent, so it gives up the
        // capabilities either way.
        struct capability caps[CHANNEL_MAX_MESSAGE_CAPS];
        size_t taken = 0;
        for (size_t i = 0; i < call.request_cap_count; ++i) {
          int err = cap_table_take(cnode, slots[i], CAP_TYPE_NONE,
                                   CAP_RIGHT_GRANT, &caps[taken]);
          if (err == SYS_OK) {
            ++taken;
          } else if (result == SYS_OK) {
            result = err;
          }
        }
        if (result == SYS_OK) {
          // Only returns if nothing was sent.
          result = channel_call(cap_channel.object, current, &call, caps,
                                (uint64_t)args[2]);
        }
        for (size_t i = 0; i < taken; ++i) {
          cap_release(&caps[i]);
        }
        cap_release(&cap_channel);
        *ret0 = (trap_register_t)result;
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
        int lookup_res = cap_table_acquire(cnode, obj_slot, CAP_TYPE_CHANNEL,
                                           CAP_RIGHT_READ, &cap);
        if (lookup_res != SYS_OK) {
          *ret0 = (trap_register_t)lookup_res;
          break;
        }

        struct channel_endpoint* ep = (struct channel_endpoint*)cap.object;
        uint32_t observed = 0;
        int wait_res = channel_wait_one(ep, signals, timeout_ns, &observed);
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
        int result =
            cap_table_acquire(cnode, (cap_ptr_t)args[0], CAP_TYPE_CHANNEL,
                              CAP_RIGHT_READ, &cap_channel);
        if (result != SYS_OK) {
          *ret0 = (trap_register_t)result;
          break;
        }
        if (unbind) {
          channel_bind(cap_channel.object, 0, NULL, 0);
        } else {
          struct capability cap;
          result =
              cap_table_acquire(cnode, notification_slot, CAP_TYPE_NOTIFICATION,
                                CAP_RIGHT_WRITE, &cap);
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
                                   : notification_create(caller_proc->budget,
                                                         &notification);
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
        int result = bits == 0 ? SYS_ERR_INVALID_ARG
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
          result =
              cap_table_insert(cnode, (cap_ptr_t)args[3], &cap, &assigned_slot);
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
          result = args[1] > UINT32_MAX || args[2] > UINT32_MAX
                       ? SYS_ERR_INVALID_ARG
                       : irq_create(caller_proc->budget,
                                    irq_range_from_cap(&cap), (uint32_t)args[1],
                                    (uint32_t)args[2], &irq);
        }
        cap_ptr_t assigned_slot = 0;
        if (result == SYS_OK) {
          cap = (struct capability){
              .type = CAP_TYPE_IRQ,
              .rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_GRANT,
              .object = irq,
          };
          result =
              cap_table_insert(cnode, (cap_ptr_t)args[3], &cap, &assigned_slot);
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
        int result =
            !unbind && bits == 0
                ? SYS_ERR_INVALID_ARG
                : cap_table_acquire(cnode, (cap_ptr_t)args[0], CAP_TYPE_IRQ,
                                    CAP_RIGHT_WRITE, &cap_irq);
        if (result != SYS_OK) {
          *ret0 = (trap_register_t)result;
          break;
        }
        if (unbind) {
          irq_bind(cap_irq.object, NULL, 0);
        } else {
          struct capability cap;
          result =
              cap_table_acquire(cnode, notification_slot, CAP_TYPE_NOTIFICATION,
                                CAP_RIGHT_WRITE, &cap);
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
        // The new capability takes over this reference.
        int lookup_res = cap_table_acquire(cnode, vspace_slot, CAP_TYPE_VSPACE,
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
        if (ins_res != SYS_OK) {
          cap_release(&cap_cnode);
        }
        *ret0 = (trap_register_t)ins_res;
        if (ret1 != NULL) {
          *ret1 = (trap_register_t)assigned_slot;
        }
        break;
      }

    case SYSCALL_CAP_COPY:
    case SYSCALL_CAP_MOVE:
      {
        if (cnode == NULL) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }

        cap_ptr_t src_slot = (cap_ptr_t)args[0];
        cap_ptr_t dest_cnode_slot = (cap_ptr_t)args[1];
        cap_ptr_t dest_slot = (cap_ptr_t)args[2];
        uint8_t rights_mask = (uint8_t)args[3];

        struct capability source_cap;
        int source_res =
            cap_table_lookup(cnode, src_slot, CAP_TYPE_NONE, 0, &source_cap);
        if (source_res != SYS_OK) {
          *ret0 = (trap_register_t)source_res;
          break;
        }

        struct capability cap_cnode = {0};
        struct capability_table* dest_table = cnode;
        if (dest_cnode_slot != 0 && dest_cnode_slot != CAP_SLOT_CNODE) {
          int cnode_res =
              cap_table_acquire(cnode, dest_cnode_slot, CAP_TYPE_CNODE,
                                CAP_RIGHT_WRITE, &cap_cnode);
          if (cnode_res != SYS_OK) {
            *ret0 = (trap_register_t)cnode_res;
            break;
          }
          dest_table = (struct capability_table*)cap_cnode.object;
        }

        cap_ptr_t assigned_slot = 0;
        int copy_res =
            syscall_num == SYSCALL_CAP_MOVE
                ? cap_table_move(cnode, src_slot, dest_table, dest_slot,
                                 &assigned_slot)
                : cap_table_copy(cnode, src_slot, dest_table, dest_slot,
                                 rights_mask, &assigned_slot);
        cap_release(&cap_cnode);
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
        if (slot >= CAP_TABLE_MAX_SLOTS) {
          *ret0 = (trap_register_t)SYS_ERR_INVALID_ARG;
          break;
        }
        struct capability cap;
        // Deleting an empty slot succeeds.
        if (cap_table_take(cnode, slot, CAP_TYPE_NONE, 0, &cap) == SYS_OK) {
          cap_release(&cap);
        }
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
