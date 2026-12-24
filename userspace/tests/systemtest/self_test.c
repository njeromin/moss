#include "self_test.h"

#include <stdbool.h>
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

// Pass a channel addresses which the process cannot use in that way, and an end
// which it cannot send.
static bool bad_messages_fail(void) {
  uint32_t a;
  uint32_t b;
  uint32_t frame;
  void* read_only;
  void* page;
  if (sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &a, &b) != SYS_OK ||
      sys_frame_alloc(1, CAP_SLOT_ANY, &frame) != SYS_OK ||
      vm_map(frame, 0, MAP_TO_END, PROT_READ, &read_only) != SYS_OK ||
      vm_map(frame, 0, MAP_TO_END, PROT_READ | PROT_WRITE, &page) != SYS_OK) {
    return false;
  }
  const uint32_t cap = frame;
  // Reaches from the last bytes of a page into the unused one after it.
  uint8_t* const across = (uint8_t*)page + FRAME_SIZE - 2;
  void* const bad[] = {NULL, (void*)8, (uint8_t*)page + FRAME_SIZE, across,
                       (void*)0x3fffffffffULL,
                       // The page tables ignore this bit.
                       (void*)((uintptr_t)page | 0x8000000000ULL),
                       (void*)0xffffffff80200000ULL, (void*)(UINTPTR_MAX - 3)};
  const size_t count = sizeof(bad) / sizeof(bad[0]);
  for (size_t i = 0; i < count; ++i) {
    if (sys_channel_write(a, bad[i], 8, &cap, 1) != SYS_ERR_INVALID_ARG ||
        sys_channel_write(a, "12345678", 8, bad[i], 1) != SYS_ERR_INVALID_ARG) {
      return false;
    }
  }
  if (sys_channel_write(a, "12345678", 8, &cap, 1) != SYS_OK) {
    return false;
  }
  // An end cannot be sent to itself, where nothing could ever receive it, but the
  // sender keeps it.
  if (sys_channel_write(a, NULL, 0, &b, 1) != SYS_ERR_INVALID_ARG) {
    return false;
  }
  uint8_t data[8];
  uint32_t slot;
  size_t size;
  size_t caps;
  for (size_t i = 0; i <= count; ++i) {
    void* target = i < count ? bad[i] : read_only;
    if (sys_channel_read(b, target, 8, &size, &slot, 1, &caps) !=
            SYS_ERR_INVALID_ARG ||
        sys_channel_read(b, data, 8, &size, target, 1, &caps) !=
            SYS_ERR_INVALID_ARG) {
      return false;
    }
  }
  // Reading into the last bytes of a page is fine, even if not aligned.
  uint8_t* const last = (uint8_t*)page + FRAME_SIZE - 9;
  if (sys_channel_read(b, last, 8, &size, &slot, 1, &caps) != SYS_OK ||
      size != 8 || caps != 1 || last[0] != '1' || last[7] != '8' ||
      *((const uint8_t*)read_only + FRAME_SIZE - 2) != '8') {
    return false;
  }
  // The initramfs is memory which can be read but was not allocated.
  void* initramfs;
  size_t initramfs_size;
  if (sys_memory_range_info(CAP_SLOT_INITRAMFS, MEMORY_RANGE_SIZE,
                            &initramfs_size) != SYS_OK ||
      vm_map(CAP_SLOT_INITRAMFS, 0, FRAME_SIZE, PROT_READ, &initramfs) !=
          SYS_OK ||
      sys_channel_write(a, initramfs, 8, NULL, 0) != SYS_OK ||
      vm_unmap(initramfs, FRAME_SIZE) != SYS_OK) {
    return false;
  }
  return vm_unmap(read_only, FRAME_SIZE) == SYS_OK &&
         vm_unmap(page, FRAME_SIZE) == SYS_OK &&
         sys_cap_delete(slot) == SYS_OK && sys_cap_delete(a) == SYS_OK &&
         sys_cap_delete(b) == SYS_OK;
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
  err =
      sys_vspace_create(0, MEMORY_UNLIMITED, CAP_SLOT_ANY, &child_vspace_slot);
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

  // Bad messages fail without losing anything
  if (!bad_messages_fail()) {
    return 29;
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
    size_t high_size;
    size_t high_base;
    if (sys_memory_range_info(CAP_SLOT_PCI_MEMORY64, MEMORY_RANGE_SIZE,
                              &high_size) == SYS_OK &&
        (high_size == 0 ||
         sys_memory_range_info(CAP_SLOT_PCI_MEMORY64,
                               MEMORY_RANGE_DEVICE_ADDRESS,
                               &high_base) != SYS_OK ||
         ((high_base | high_size) & (FRAME_SIZE - 1)) != 0)) {
      return 30;
    }
  }

  // Test 19: The address of ordinary memory is not revealed
  if (sys_memory_range_info(CAP_SLOT_INITRAMFS, MEMORY_RANGE_DEVICE_ADDRESS,
                            NULL) != SYS_ERR_INVALID_ARG) {
    return 27;
  }

  // All tests passed successfully!
  return 0;
}
