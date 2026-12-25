#pragma once

#include <common/cpu_set.h>
#include <common/syscall.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__riscv)

// The kernel always writes both a0 and a1, and keeps every other register.
static inline long _syscall0(long num) {
  register long a7 __asm__("a7") = num;
  register long a0 __asm__("a0");
  __asm__ volatile("ecall" : "=r"(a0) : "r"(a7) : "a1", "memory");
  return a0;
}

static inline long _syscall1(long num, long a0) {
  register long a7 __asm__("a7") = num;
  register long r0 __asm__("a0") = a0;
  __asm__ volatile("ecall" : "+r"(r0) : "r"(a7) : "a1", "memory");
  return r0;
}

static inline long _syscall2(long num, long a0, long a1, long* out1) {
  register long a7 __asm__("a7") = num;
  register long r0 __asm__("a0") = a0;
  register long r1 __asm__("a1") = a1;
  __asm__ volatile("ecall" : "+r"(r0), "+r"(r1) : "r"(a7) : "memory");
  if (out1 != NULL) {
    *out1 = r1;
  }
  return r0;
}

static inline long _syscall3(long num, long a0, long a1, long a2) {
  register long a7 __asm__("a7") = num;
  register long r0 __asm__("a0") = a0;
  register long r1 __asm__("a1") = a1;
  register long r2 __asm__("a2") = a2;
  __asm__ volatile("ecall" : "+r"(r0), "+r"(r1), "+r"(r2) : "r"(a7) : "memory");
  return r0;
}

static inline long _syscall3_ret(long num, long a0, long a1, long a2,
                                 long* out1) {
  register long a7 __asm__("a7") = num;
  register long r0 __asm__("a0") = a0;
  register long r1 __asm__("a1") = a1;
  register long r2 __asm__("a2") = a2;
  __asm__ volatile("ecall"
                   : "+r"(r0), "+r"(r1), "+r"(r2)
                   : "r"(a7)
                   : "memory");
  if (out1 != NULL) {
    *out1 = r1;
  }
  return r0;
}

static inline long _syscall4(long num, long a0, long a1, long a2, long a3,
                             long* out1) {
  register long a7 __asm__("a7") = num;
  register long r0 __asm__("a0") = a0;
  register long r1 __asm__("a1") = a1;
  register long r2 __asm__("a2") = a2;
  register long r3 __asm__("a3") = a3;
  __asm__ volatile("ecall"
                   : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3)
                   : "r"(a7)
                   : "memory");
  if (out1 != NULL) {
    *out1 = r1;
  }
  return r0;
}

static inline long _syscall5(long num, long a0, long a1, long a2, long a3,
                             long a4, long* out1) {
  register long a7 __asm__("a7") = num;
  register long r0 __asm__("a0") = a0;
  register long r1 __asm__("a1") = a1;
  register long r2 __asm__("a2") = a2;
  register long r3 __asm__("a3") = a3;
  register long r4 __asm__("a4") = a4;
  __asm__ volatile("ecall"
                   : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3), "+r"(r4)
                   : "r"(a7)
                   : "memory");
  if (out1 != NULL) {
    *out1 = r1;
  }
  return r0;
}

static inline long _syscall6(long num, long a0, long a1, long a2, long a3,
                             long a4, long a5, long* out1) {
  register long a7 __asm__("a7") = num;
  register long r0 __asm__("a0") = a0;
  register long r1 __asm__("a1") = a1;
  register long r2 __asm__("a2") = a2;
  register long r3 __asm__("a3") = a3;
  register long r4 __asm__("a4") = a4;
  register long r5 __asm__("a5") = a5;
  __asm__ volatile("ecall"
                   : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3), "+r"(r4), "+r"(r5)
                   : "r"(a7)
                   : "memory");
  if (out1 != NULL) {
    *out1 = r1;
  }
  return r0;
}

#endif

// User-friendly wrappers

static inline void sys_yield(void) {
  _syscall0(SYSCALL_YIELD);
}

static inline _Noreturn void sys_exit(int code) {
  _syscall1(SYSCALL_EXIT, code);
  for (;;) {
  }
}

static inline _Noreturn void sys_process_exit(int code) {
  _syscall1(SYSCALL_PROCESS_EXIT, code);
  for (;;) {
  }
}

static inline int sys_debug_log(const char* text, size_t length) {
  return (int)_syscall2(SYSCALL_DEBUG_LOG, (long)text, (long)length, NULL);
}

static inline int sys_memory_range_info(uint32_t range_slot, uint32_t field,
                                        size_t* value) {
  long r1 = 0;
  long res = _syscall2(SYSCALL_MEMORY_RANGE_INFO, (long)range_slot, (long)field,
                       &r1);
  if (res == SYS_OK && value != NULL) {
    *value = (size_t)r1;
  }
  return (int)res;
}

static inline int sys_memory_range_slice(uint32_t range_slot, size_t offset,
                                         size_t size, uint32_t out_slot,
                                         uint32_t* assigned_slot) {
  long r1 = 0;
  long res = _syscall4(SYSCALL_MEMORY_RANGE_SLICE, (long)range_slot,
                       (long)offset, (long)size, (long)out_slot, &r1);
  if (res == SYS_OK && assigned_slot != NULL) {
    *assigned_slot = (uint32_t)r1;
  }
  return (int)res;
}

static inline int sys_device_range_create(uint32_t devices_slot,
                                          uint64_t address, size_t size,
                                          uint32_t out_slot,
                                          uint32_t* assigned_slot) {
  long r1 = 0;
  long res = _syscall4(SYSCALL_DEVICE_RANGE_CREATE, (long)devices_slot,
                       (long)address, (long)size, (long)out_slot, &r1);
  if (res == SYS_OK && assigned_slot != NULL) {
    *assigned_slot = (uint32_t)r1;
  }
  return (int)res;
}

static inline int sys_frame_alloc(size_t count, uint32_t out_slot,
                                  uint32_t* assigned_slot) {
  long r1 = 0;
  long res = _syscall2(SYSCALL_FRAME_ALLOC, (long)count, (long)out_slot, &r1);
  if (res == SYS_OK && assigned_slot != NULL) {
    *assigned_slot = (uint32_t)r1;
  }
  return (int)res;
}

// address_bits is the width of address which the device can use, up to 64.
static inline int sys_dma_context_create(uint32_t bridge_slot,
                                         uint32_t requester_id,
                                         uint32_t address_bits,
                                         uint32_t payer_vspace_slot,
                                         uint32_t out_slot,
                                         uint32_t* assigned_slot) {
  long r1 = 0;
  long res = _syscall5(SYSCALL_DMA_CONTEXT_CREATE, (long)bridge_slot,
                       (long)requester_id, (long)address_bits,
                       (long)payer_vspace_slot, (long)out_slot, &r1);
  if (res == SYS_OK && assigned_slot != NULL) {
    *assigned_slot = (uint32_t)r1;
  }
  return (int)res;
}

static inline int sys_frame_info(uint32_t frame_slot, size_t* size) {
  long r1 = 0;
  long res = _syscall2(SYSCALL_FRAME_INFO, (long)frame_slot, 0, &r1);
  if (res == SYS_OK && size != NULL) {
    *size = (size_t)r1;
  }
  return (int)res;
}

static inline int sys_frame_slice(uint32_t frame_slot, size_t offset,
                                  size_t size, uint32_t out_slot,
                                  uint32_t* assigned_slot) {
  long r1 = 0;
  long res = _syscall4(SYSCALL_FRAME_SLICE, (long)frame_slot, (long)offset,
                       (long)size, (long)out_slot, &r1);
  if (res == SYS_OK && assigned_slot != NULL) {
    *assigned_slot = (uint32_t)r1;
  }
  return (int)res;
}

// access is a combination of PROT_READ and PROT_WRITE.
static inline int sys_dma_map(uint32_t context_slot, uint32_t frame_slot,
                              size_t offset, size_t size, uint32_t access,
                              uint32_t out_slot,
                              uint32_t* assigned_slot) {
  long r1 = 0;
  long res = _syscall6(SYSCALL_DMA_MAP, (long)context_slot, (long)frame_slot,
                       (long)offset, (long)size, (long)access, (long)out_slot,
                       &r1);
  if (res == SYS_OK && assigned_slot != NULL) {
    *assigned_slot = (uint32_t)r1;
  }
  return (int)res;
}

static inline int sys_dma_mapping_info(uint32_t mapping_slot,
                                       uint64_t* device_addr) {
  long r1 = 0;
  long res = _syscall2(SYSCALL_DMA_MAPPING_INFO, (long)mapping_slot, 0, &r1);
  if (res == SYS_OK && device_addr != NULL) {
    *device_addr = (uint64_t)r1;
  }
  return (int)res;
}

static inline int sys_vspace_create(size_t reserved, size_t limit,
                                    uint32_t out_slot,
                                    uint32_t* assigned_slot) {
  long r1 = 0;
  long res = _syscall4(SYSCALL_VSPACE_CREATE, (long)reserved, (long)limit,
                       (long)out_slot, 0, &r1);
  if (res == SYS_OK && assigned_slot != NULL) {
    *assigned_slot = (uint32_t)r1;
  }
  return (int)res;
}

static inline int sys_vspace_info(uint32_t vspace_slot, uint32_t field,
                                  size_t* value) {
  long r1 = 0;
  long res =
      _syscall2(SYSCALL_VSPACE_INFO, (long)vspace_slot, (long)field, &r1);
  if (res == SYS_OK && value != NULL) {
    *value = (size_t)r1;
  }
  return (int)res;
}

static inline int sys_vspace_destroy(uint32_t vspace_slot) {
  return (int)_syscall1(SYSCALL_VSPACE_DESTROY, (long)vspace_slot);
}

static inline int sys_vspace_map(uint32_t vspace_slot, uint32_t frame_slot,
                                 uintptr_t vaddr, size_t offset, size_t size,
                                 uint32_t access, uintptr_t* mapped) {
  long r1 = 0;
  long res = _syscall6(SYSCALL_VSPACE_MAP, (long)vspace_slot, (long)frame_slot,
                       (long)vaddr, (long)offset, (long)size, (long)access, &r1);
  if (res == SYS_OK && mapped != NULL) {
    *mapped = (uintptr_t)r1;
  }
  return (int)res;
}

static inline int sys_vspace_unmap(uint32_t vspace_slot, uintptr_t vaddr,
                                   size_t size) {
  return (int)_syscall3(SYSCALL_VSPACE_UNMAP, (long)vspace_slot, (long)vaddr,
                        (long)size);
}

static inline int sys_task_create(uint32_t vspace_slot, uintptr_t entry,
                                  uintptr_t arg0, uint32_t out_slot,
                                  uint32_t* assigned_slot) {
  long r1 = 0;
  long res = _syscall4(SYSCALL_TASK_CREATE, (long)vspace_slot, (long)entry,
                        (long)arg0, (long)out_slot, &r1);
  if (res == SYS_OK && assigned_slot != NULL) {
    *assigned_slot = (uint32_t)r1;
  }
  return (int)res;
}

static inline int sys_task_configure(uint32_t task_slot, uintptr_t pc,
                                     uintptr_t sp, uintptr_t arg0) {
  return (int)_syscall4(SYSCALL_TASK_CONFIGURE, (long)task_slot, (long)pc,
                        (long)sp, (long)arg0, NULL);
}

static inline int sys_task_start(uint32_t task_slot, uint8_t priority) {
  return (int)_syscall2(SYSCALL_TASK_START, (long)task_slot, (long)priority,
                        NULL);
}

static inline int sys_task_suspend(uint32_t task_slot) {
  return (int)_syscall1(SYSCALL_TASK_SUSPEND, (long)task_slot);
}

// A set of NULL stands for all CPUs.
static inline int sys_task_set_affinity(uint32_t task_slot,
                                        const struct cpu_set* set) {
  return (int)_syscall2(SYSCALL_TASK_SET_AFFINITY, (long)task_slot, (long)set,
                        NULL);
}

static inline int sys_cpu_info(uint32_t field, size_t* value) {
  long r1 = 0;
  long res = _syscall2(SYSCALL_CPU_INFO, (long)field, 0, &r1);
  if (res == SYS_OK && value != NULL) {
    *value = (size_t)r1;
  }
  return (int)res;
}

static inline int sys_clock_get(uint64_t* nanoseconds) {
  long r1 = 0;
  long res = _syscall2(SYSCALL_CLOCK_GET, 0, 0, &r1);
  if (res == SYS_OK && nanoseconds != NULL) {
    *nanoseconds = (uint64_t)r1;
  }
  return (int)res;
}

static inline int sys_clock_frequency(uint64_t* hertz) {
  long r1 = 0;
  long res = _syscall2(SYSCALL_CLOCK_FREQUENCY, 0, 0, &r1);
  if (res == SYS_OK && hertz != NULL) {
    *hertz = (uint64_t)r1;
  }
  return (int)res;
}

static inline int sys_system_reset(uint32_t power_slot, uint32_t type) {
  return (int)_syscall2(SYSCALL_SYSTEM_RESET, (long)power_slot, (long)type,
                        NULL);
}

static inline int sys_futex_wait(const uint32_t* word, uint32_t expected,
                                 uint64_t timeout_ns) {
  return (int)_syscall3(SYSCALL_FUTEX_WAIT, (long)word, (long)expected,
                        (long)timeout_ns);
}

static inline int sys_futex_wake(const uint32_t* word, size_t count,
                                 size_t* woken) {
  long r1 = 0;
  long res = _syscall2(SYSCALL_FUTEX_WAKE, (long)word, (long)count, &r1);
  if (res == SYS_OK && woken != NULL) {
    *woken = (size_t)r1;
  }
  return (int)res;
}

static inline int sys_cnode_create(uint32_t vspace_slot, uint32_t out_slot,
                                   uint32_t* assigned_slot) {
  long r1 = 0;
  long res =
      _syscall2(SYSCALL_CNODE_CREATE, (long)vspace_slot, (long)out_slot, &r1);
  if (res == SYS_OK && assigned_slot != NULL) {
    *assigned_slot = (uint32_t)r1;
  }
  return (int)res;
}

static inline int sys_cap_copy(uint32_t src_slot, uint32_t dest_cnode_slot,
                               uint32_t dest_slot, uint8_t rights_mask,
                               uint32_t* assigned_slot) {
  long r1 = 0;
  long res = _syscall4(SYSCALL_CAP_COPY, (long)src_slot, (long)dest_cnode_slot,
                       (long)dest_slot, (long)rights_mask, &r1);
  if (res == SYS_OK && assigned_slot != NULL) {
    *assigned_slot = (uint32_t)r1;
  }
  return (int)res;
}

static inline int sys_cap_move(uint32_t src_slot, uint32_t dest_cnode_slot,
                               uint32_t dest_slot, uint32_t* assigned_slot) {
  long r1 = 0;
  long res = _syscall3_ret(SYSCALL_CAP_MOVE, (long)src_slot,
                           (long)dest_cnode_slot, (long)dest_slot, &r1);
  if (res == SYS_OK && assigned_slot != NULL) {
    *assigned_slot = (uint32_t)r1;
  }
  return (int)res;
}

static inline int sys_cap_delete(uint32_t slot) {
  return (int)_syscall1(SYSCALL_CAP_DELETE, (long)slot);
}

static inline int sys_channel_create(uint32_t flags, uint32_t out_slot_a,
                                     uint32_t out_slot_b,
                                     uint32_t* assigned_slot_a,
                                     uint32_t* assigned_slot_b) {
  long r1 = 0;
  long res = _syscall3_ret(SYSCALL_CHANNEL_CREATE, (long)flags, (long)out_slot_a,
                           (long)out_slot_b, &r1);
  if (res == SYS_OK) {
    if (assigned_slot_a != NULL) {
      *assigned_slot_a = (uint32_t)(r1 & 0xffffffff);
    }
    if (assigned_slot_b != NULL) {
      *assigned_slot_b = (uint32_t)((r1 >> 32) & 0xffffffff);
    }
  }
  return (int)res;
}

static inline int sys_channel_write(uint32_t channel_slot, const void* data,
                                    size_t num_bytes, const uint32_t* caps,
                                    size_t num_caps) {
  return (int)_syscall5(SYSCALL_CHANNEL_WRITE, (long)channel_slot, (long)data,
                        (long)num_bytes, (long)caps, (long)num_caps, NULL);
}

static inline int sys_channel_read(uint32_t channel_slot, void* data_out,
                                   size_t max_bytes, size_t* actual_bytes,
                                   uint32_t* caps_out, size_t max_caps,
                                   size_t* actual_caps) {
  long r1 = 0;
  long res = _syscall5(SYSCALL_CHANNEL_READ, (long)channel_slot, (long)data_out,
                       (long)max_bytes, (long)caps_out, (long)max_caps, &r1);
  if (actual_bytes != NULL) {
    *actual_bytes = (size_t)(r1 & 0xffffffff);
  }
  if (actual_caps != NULL) {
    *actual_caps = (size_t)((r1 >> 32) & 0xffffffff);
  }
  return (int)res;
}

static inline int sys_channel_call(uint32_t channel_slot,
                                   const struct channel_call* call,
                                   uint64_t timeout_ns, size_t* reply_size,
                                   size_t* reply_cap_count) {
  long r1 = 0;
  long res = _syscall3_ret(SYSCALL_CHANNEL_CALL, (long)channel_slot, (long)call,
                           (long)timeout_ns, &r1);
  if (reply_size != NULL) {
    *reply_size = (size_t)(r1 & 0xffffffff);
  }
  if (reply_cap_count != NULL) {
    *reply_cap_count = (size_t)((r1 >> 32) & 0xffffffff);
  }
  return (int)res;
}

static inline int sys_channel_bind(uint32_t channel_slot, uint32_t signals,
                                   uint32_t notification_slot, uint64_t bits) {
  return (int)_syscall4(SYSCALL_CHANNEL_BIND, (long)channel_slot, (long)signals,
                        (long)notification_slot, (long)bits, NULL);
}

static inline int sys_notification_create(uint32_t out_slot,
                                          uint32_t* assigned_slot) {
  long r1 = 0;
  long res = _syscall2(SYSCALL_NOTIFICATION_CREATE, (long)out_slot, 0, &r1);
  if (res == SYS_OK && assigned_slot != NULL) {
    *assigned_slot = (uint32_t)r1;
  }
  return (int)res;
}

static inline int sys_notification_signal(uint32_t slot, uint64_t bits) {
  return (int)_syscall2(SYSCALL_NOTIFICATION_SIGNAL, (long)slot, (long)bits,
                        NULL);
}

static inline int sys_notification_wait(uint32_t slot, uint64_t timeout_ns,
                                        uint64_t* bits) {
  long r1 = 0;
  long res = _syscall2(SYSCALL_NOTIFICATION_WAIT, (long)slot, (long)timeout_ns,
                       &r1);
  if (bits != NULL) {
    *bits = (uint64_t)r1;
  }
  return (int)res;
}

static inline int sys_irq_range_slice(uint32_t range_slot, uint32_t first,
                                      uint32_t count, uint32_t out_slot,
                                      uint32_t* assigned_slot) {
  long r1 = 0;
  long res = _syscall4(SYSCALL_IRQ_RANGE_SLICE, (long)range_slot, (long)first,
                       (long)count, (long)out_slot, &r1);
  if (res == SYS_OK && assigned_slot != NULL) {
    *assigned_slot = (uint32_t)r1;
  }
  return (int)res;
}

static inline int sys_irq_create(uint32_t range_slot, uint32_t line,
                                 uint32_t flags, uint32_t out_slot,
                                 uint32_t* assigned_slot) {
  long r1 = 0;
  long res = _syscall4(SYSCALL_IRQ_CREATE, (long)range_slot, (long)line,
                       (long)flags, (long)out_slot, &r1);
  if (res == SYS_OK && assigned_slot != NULL) {
    *assigned_slot = (uint32_t)r1;
  }
  return (int)res;
}

static inline int sys_irq_bind(uint32_t irq_slot, uint32_t notification_slot,
                               uint64_t bits) {
  return (int)_syscall3_ret(SYSCALL_IRQ_BIND, (long)irq_slot,
                            (long)notification_slot, (long)bits, NULL);
}

static inline int sys_irq_ack(uint32_t irq_slot) {
  return (int)_syscall2(SYSCALL_IRQ_ACK, (long)irq_slot, 0, NULL);
}

static inline int sys_object_wait_one(uint32_t obj_slot, uint32_t signals,
                                      uint64_t timeout_ns,
                                      uint32_t* observed_signals) {
  long r1 = 0;
  long res = _syscall3_ret(SYSCALL_OBJECT_WAIT_ONE, (long)obj_slot,
                           (long)signals, (long)timeout_ns, &r1);
  if (observed_signals != NULL) {
    *observed_signals = (uint32_t)r1;
  }
  return (int)res;
}
