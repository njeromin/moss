#include "self_test.h"

#include <syscall.h>
#include <vm.h>

static volatile int child_executed = 0;

static void child_entry(uintptr_t arg) {
  child_executed = (int)arg;
  sys_exit(0);
}

// Find free addresses by mapping something there for a moment.
static int find_free(size_t frames, uintptr_t* address) {
  uint32_t frame;
  int err = sys_frame_alloc(frames, CAP_SLOT_ANY, &frame);
  if (err != SYS_OK) {
    return err;
  }
  void* mapped;
  err = vm_map(frame, 0, MAP_TO_END, PROT_READ, &mapped);
  sys_cap_delete(frame);
  if (err != SYS_OK) {
    return err;
  }
  *address = (uintptr_t)mapped;
  return vm_unmap(mapped, frames * FRAME_SIZE);
}

int self_test(void) {
  // Test 1: Frame allocation
  uint32_t frame_slot = 0;
  int err = sys_frame_alloc(1, CAP_SLOT_ANY, &frame_slot);
  if (err != SYS_OK) {
    return 1;
  }

  // Test 2: Map frame into self VSpace
  uintptr_t test_vaddr;
  if (find_free(2, &test_vaddr) != SYS_OK) {
    return 2;
  }
  err = sys_vspace_map(CAP_SLOT_VSPACE, frame_slot, test_vaddr, 0, MAP_TO_END,
                       PROT_USER | PROT_READ | PROT_WRITE, NULL);
  if (err != SYS_OK) {
    return 2;
  }

  // Test 3: Read and write to the mapped memory page
  volatile uint32_t* ptr = (volatile uint32_t*)test_vaddr;
  *ptr = 0xdeadbeef;
  if (*ptr != 0xdeadbeef) {
    return 3;
  }

  // Test 4: Unmap virtual memory range
  err = sys_vspace_unmap(CAP_SLOT_VSPACE, test_vaddr, 4096);
  if (err != SYS_OK) {
    return 4;
  }

  // Test 5: Free physical frame
  err = sys_cap_delete(frame_slot);
  if (err != SYS_OK) {
    return 5;
  }

  // Test 6: Create a child VSpace
  uint32_t child_vspace_slot = 0;
  err = sys_vspace_create(CAP_SLOT_ANY, &child_vspace_slot);
  if (err != SYS_OK) {
    return 6;
  }

  // Test 7: Destroy child VSpace
  err = sys_vspace_destroy(child_vspace_slot);
  if (err != SYS_OK) {
    return 7;
  }

  // Test 8: Task creation and execution
  uint32_t task_slot = 0;
  err = sys_task_create(CAP_SLOT_VSPACE, (uintptr_t)child_entry, 123,
                        CAP_SLOT_ANY, &task_slot);
  if (err != SYS_OK) {
    return 8;
  }

  // Test 9: Start the created task
  err = sys_task_start(task_slot, 10);
  if (err != SYS_OK) {
    return 9;
  }

  // Test 10: Wait for child task to execute
  while (child_executed != 123) {
    sys_yield();
  }

  // Test 11: Channel creation
  uint32_t ep_a = 0;
  uint32_t ep_b = 0;
  err = sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &ep_a, &ep_b);
  if (err != SYS_OK || ep_a == 0 || ep_b == 0) {
    return 11;
  }

  // Test 12: Channel write and read data
  const char test_str[] = "channel_ipc_works";
  err = sys_channel_write(ep_a, test_str, sizeof(test_str), NULL, 0);
  if (err != SYS_OK) {
    return 12;
  }

  uint32_t observed_sig = 0;
  err = sys_object_wait_one(ep_b, SIGNAL_READABLE, 0, &observed_sig);
  if (err != SYS_OK || !(observed_sig & SIGNAL_READABLE)) {
    return 13;
  }

  char read_buf[32] = {0};
  size_t actual_bytes = 0;
  size_t actual_caps = 0;
  err = sys_channel_read(ep_b, read_buf, sizeof(read_buf), &actual_bytes, NULL,
                         0, &actual_caps);
  if (err != SYS_OK || actual_bytes != sizeof(test_str)) {
    return 14;
  }

  for (size_t i = 0; i < sizeof(test_str); i++) {
    if (read_buf[i] != test_str[i]) {
      return 15;
    }
  }

  // Test 13: Capability transfer over channel
  uint32_t cap_frame = 0;
  err = sys_frame_alloc(1, CAP_SLOT_ANY, &cap_frame);
  if (err != SYS_OK) {
    return 16;
  }

  uint32_t send_caps[1] = {cap_frame};
  err = sys_channel_write(ep_b, "frame_pass", 10, send_caps, 1);
  if (err != SYS_OK) {
    return 17;
  }

  uint32_t recv_caps[1] = {0};
  err = sys_channel_read(ep_a, read_buf, sizeof(read_buf), &actual_bytes,
                         recv_caps, 1, &actual_caps);
  if (err != SYS_OK || actual_caps != 1 || recv_caps[0] == 0) {
    return 18;
  }

  // Map the received transferred frame
  uintptr_t transferred_vaddr = test_vaddr + FRAME_SIZE;
  err = sys_vspace_map(CAP_SLOT_VSPACE, recv_caps[0], transferred_vaddr, 0,
                       MAP_TO_END, PROT_USER | PROT_READ | PROT_WRITE, NULL);
  if (err != SYS_OK) {
    return 19;
  }

  volatile uint32_t* trans_ptr = (volatile uint32_t*)transferred_vaddr;
  *trans_ptr = 0xcafebabe;
  if (*trans_ptr != 0xcafebabe) {
    return 20;
  }

  sys_vspace_unmap(CAP_SLOT_VSPACE, transferred_vaddr, 4096);
  sys_cap_delete(recv_caps[0]);

  // Test 14: Peer closed signalling
  sys_cap_delete(ep_a);

  observed_sig = 0;
  err = sys_object_wait_one(ep_b, SIGNAL_PEER_CLOSED, 0, &observed_sig);
  if (!(observed_sig & SIGNAL_PEER_CLOSED)) {
    return 21;
  }

  sys_cap_delete(ep_b);

  // Test 15: A frame's size cannot be forged by changing its badge
  uint32_t forged_slot = 0;
  err = sys_frame_alloc(1, CAP_SLOT_ANY, &frame_slot);
  if (err != SYS_OK ||
      sys_cap_copy(frame_slot, CAP_SLOT_CNODE, CAP_SLOT_ANY, 0, 1024,
                   &forged_slot) != SYS_ERR_INVALID_ARG) {
    return 22;
  }
  sys_cap_delete(frame_slot);

  // Test 16: Memory ranges cannot be executed or written without rights
  if (sys_vspace_map(CAP_SLOT_VSPACE, CAP_SLOT_INITRAMFS, test_vaddr, 0,
                     MAP_TO_END, PROT_READ | PROT_EXEC,
                     NULL) != SYS_ERR_RIGHTS ||
      sys_vspace_map(CAP_SLOT_VSPACE, CAP_SLOT_INITRAMFS, test_vaddr, 0,
                     MAP_TO_END, PROT_READ | PROT_WRITE,
                     NULL) != SYS_ERR_RIGHTS) {
    return 23;
  }

  // Test 17: Logging rejects unmapped and kernel addresses
  if (sys_debug_log((const char*)test_vaddr, 16) != SYS_ERR_INVALID_ARG ||
      sys_debug_log((const char*)0xffffffff80000000ULL, 16) !=
          SYS_ERR_INVALID_ARG) {
    return 24;
  }

  // Test 18: Slices of a device range stay inside it and reach the right page
  size_t config_size;
  if (sys_memory_range_info(CAP_SLOT_PCI_CONFIG, MEMORY_RANGE_SIZE,
                            &config_size) == SYS_OK) {
    const size_t device_1 = 1 << 15;
    uint32_t outer;
    uint32_t inner;
    size_t base;
    size_t address;
    if (sys_memory_range_slice(CAP_SLOT_PCI_CONFIG, 0, config_size + FRAME_SIZE,
                               CAP_SLOT_ANY, &outer) != SYS_ERR_INVALID_ARG ||
        sys_memory_range_slice(CAP_SLOT_PCI_CONFIG, config_size, FRAME_SIZE,
                               CAP_SLOT_ANY, &outer) != SYS_ERR_INVALID_ARG ||
        sys_memory_range_slice(CAP_SLOT_PCI_CONFIG, FRAME_SIZE,
                               (size_t)0 - FRAME_SIZE, CAP_SLOT_ANY,
                               &outer) != SYS_ERR_INVALID_ARG ||
        sys_memory_range_slice(CAP_SLOT_PCI_CONFIG, 8, FRAME_SIZE, CAP_SLOT_ANY,
                               &outer) != SYS_ERR_INVALID_ARG ||
        sys_memory_range_slice(CAP_SLOT_PCI_CONFIG, 0, 0, CAP_SLOT_ANY,
                               &outer) != SYS_ERR_INVALID_ARG) {
      return 25;
    }
    // A slice of a slice is relative to it and cannot reach back outside.
    if (sys_memory_range_slice(CAP_SLOT_PCI_CONFIG, device_1, 2 * FRAME_SIZE,
                               CAP_SLOT_ANY, &outer) != SYS_OK ||
        sys_memory_range_slice(outer, FRAME_SIZE, 2 * FRAME_SIZE, CAP_SLOT_ANY,
                               &inner) != SYS_ERR_INVALID_ARG ||
        sys_memory_range_slice(outer, FRAME_SIZE, FRAME_SIZE, CAP_SLOT_ANY,
                               &inner) != SYS_OK ||
        sys_memory_range_info(CAP_SLOT_PCI_CONFIG, MEMORY_RANGE_DEVICE_ADDRESS,
                              &base) != SYS_OK ||
        sys_memory_range_info(inner, MEMORY_RANGE_DEVICE_ADDRESS, &address) !=
            SYS_OK ||
        address != base + device_1 + FRAME_SIZE) {
      return 26;
    }
    // Mapping a slice reaches the same registers as mapping the whole range.
    void* whole;
    if (sys_vspace_map(CAP_SLOT_VSPACE, outer, test_vaddr, 0, MAP_TO_END,
                       PROT_READ, NULL) != SYS_OK ||
        vm_map(CAP_SLOT_PCI_CONFIG, 0, MAP_TO_END, PROT_READ, &whole) !=
            SYS_OK ||
        *(const volatile uint32_t*)test_vaddr !=
            *(const volatile uint32_t*)((const uint8_t*)whole + device_1) ||
        vm_unmap(whole, config_size) != SYS_OK ||
        sys_vspace_unmap(CAP_SLOT_VSPACE, test_vaddr, 2 * FRAME_SIZE) !=
            SYS_OK) {
      return 28;
    }
    sys_cap_delete(inner);
    sys_cap_delete(outer);
  }

  // Test 19: The address of ordinary memory is not revealed
  if (sys_memory_range_info(CAP_SLOT_INITRAMFS, MEMORY_RANGE_DEVICE_ADDRESS,
                            NULL) != SYS_ERR_INVALID_ARG) {
    return 27;
  }

  // All tests passed successfully!
  return 0;
}
