#include "dma_test.h"

#include <log.h>
#include <stdbool.h>
#include <stdint.h>
#include <syscall.h>
#include <vm.h>
#include "limits_test.h"
#include "test_device.h"

// PCI address 00:01.0.
#define DEVICE 1
#define REQUESTER_ID (DEVICE << 3)

#define MIB ((size_t)1024 * 1024)

// Free addresses in this process.
#define REUSE_FRAMES 16

// Registers of iommu-testdev.
#define DEV_IDENTITY 0x00051b36
#define DEV_TRIGGER 0x00
#define DEV_IOVA_LOW 0x04
#define DEV_IOVA_HIGH 0x08
#define DEV_LENGTH 0x0c
#define DEV_RESULT 0x10
#define DEV_ARM 0x14
#define RESULT_WRITE_FAILED 0xdead0002u
#define WRITE_PATTERN 0x12345678u

static int create_context(uint32_t* slot) {
  return sys_dma_context_create(CAP_SLOT_PCI_BRIDGE, REQUESTER_ID, 64,
                                CAP_SLOT_VSPACE, CAP_SLOT_ANY, slot);
}

// Only one context may exist per device, so creating another shows whether the
// kernel has destroyed the previous one.
static bool context_exists(void) {
  uint32_t slot;
  int err = create_context(&slot);
  if (err == SYS_OK) {
    sys_cap_delete(slot);
  }
  return err == SYS_ERR_BUSY;
}

static int test_arguments(void) {
  uint32_t slot;
  if (sys_dma_context_create(CAP_SLOT_PCI_BRIDGE, 0x10000, 64, CAP_SLOT_VSPACE,
                             CAP_SLOT_ANY, &slot) != SYS_ERR_INVALID_ARG ||
      sys_dma_context_create(CAP_SLOT_PCI_BRIDGE, REQUESTER_ID, 0,
                             CAP_SLOT_VSPACE, CAP_SLOT_ANY,
                             &slot) != SYS_ERR_INVALID_ARG ||
      sys_dma_context_create(CAP_SLOT_PCI_BRIDGE, REQUESTER_ID, 65,
                             CAP_SLOT_VSPACE, CAP_SLOT_ANY,
                             &slot) != SYS_ERR_INVALID_ARG ||
      sys_dma_context_create(CAP_SLOT_VSPACE, REQUESTER_ID, 64, CAP_SLOT_VSPACE,
                             CAP_SLOT_ANY, &slot) != SYS_ERR_INVALID_CAP) {
    return 1;
  }
  // A context which cannot be stored is destroyed.
  if (sys_dma_context_create(CAP_SLOT_PCI_BRIDGE, REQUESTER_ID, 64,
                             CAP_SLOT_VSPACE, CAP_SLOT_CNODE,
                             &slot) != SYS_ERR_ALREADY_MAPPED ||
      context_exists()) {
    return 2;
  }
  return 0;
}

// Copies and mappings each keep a context alive.
static int test_references(void) {
  uint32_t context;
  uint32_t copy;
  uint32_t frame;
  uint32_t first;
  uint32_t second;
  if (create_context(&context) != SYS_OK || !context_exists() ||
      sys_cap_copy(context, CAP_SLOT_CNODE, CAP_SLOT_ANY, 0, 0, &copy) !=
          SYS_OK ||
      // Failed copies must not leave a reference behind.
      sys_cap_copy(context, CAP_SLOT_CNODE, CAP_SLOT_ANY, 0, 1, NULL) !=
          SYS_ERR_INVALID_ARG ||
      sys_cap_copy(context, CAP_SLOT_CNODE, CAP_SLOT_CNODE, 0, 0, NULL) !=
          SYS_ERR_ALREADY_MAPPED) {
    return 3;
  }
  sys_cap_delete(context);
  if (!context_exists() || sys_frame_alloc(1, CAP_SLOT_ANY, &frame) != SYS_OK ||
      sys_dma_map(copy, frame, 0, MAP_TO_END, PROT_READ, CAP_SLOT_ANY,
                  &first) != SYS_OK ||
      sys_dma_map(copy, frame, 0, MAP_TO_END, PROT_READ | PROT_WRITE,
                  CAP_SLOT_ANY, &second) != SYS_OK ||
      sys_dma_map(copy, frame, 0, MAP_TO_END, PROT_READ, CAP_SLOT_CNODE,
                  NULL) != SYS_ERR_ALREADY_MAPPED) {
    return 4;
  }
  sys_cap_delete(copy);
  sys_cap_delete(frame);
  if (!context_exists() || sys_cap_delete(first) != SYS_OK ||
      sys_dma_mapping_info(first, NULL) != SYS_ERR_INVALID_CAP ||
      !context_exists() || sys_cap_delete(second) != SYS_OK ||
      context_exists()) {
    return 5;
  }
  return 0;
}

// A device gets no more access than the frame's holder has.
static int test_rights(void) {
  uint32_t context;
  uint32_t frame;
  uint32_t read_only;
  uint32_t mapping;
  void* address;
  if (create_context(&context) != SYS_OK ||
      sys_frame_alloc(1, CAP_SLOT_ANY, &frame) != SYS_OK ||
      sys_cap_copy(frame, CAP_SLOT_CNODE, CAP_SLOT_ANY, 1, 0, &read_only) !=
          SYS_OK ||
      sys_dma_map(context, read_only, 0, MAP_TO_END, PROT_WRITE, CAP_SLOT_ANY,
                  &mapping) != SYS_ERR_RIGHTS ||
      sys_dma_map(context, read_only, 0, MAP_TO_END, PROT_READ | PROT_WRITE,
                  CAP_SLOT_ANY, &mapping) != SYS_ERR_RIGHTS ||
      vm_map(read_only, 0, MAP_TO_END, PROT_READ | PROT_WRITE, &address) !=
          SYS_ERR_RIGHTS ||
      sys_dma_map(context, frame, 0, MAP_TO_END, PROT_NONE, CAP_SLOT_ANY,
                  &mapping) != SYS_ERR_INVALID_ARG ||
      sys_dma_map(context, frame, 0, MAP_TO_END, PROT_READ | PROT_EXEC,
                  CAP_SLOT_ANY, &mapping) != SYS_ERR_INVALID_ARG ||
      sys_dma_map(context, CAP_SLOT_INITRAMFS, 0, MAP_TO_END, PROT_READ,
                  CAP_SLOT_ANY, &mapping) != SYS_ERR_INVALID_CAP ||
      sys_dma_map(context, read_only, 0, MAP_TO_END, PROT_READ, CAP_SLOT_ANY,
                  &mapping) != SYS_OK) {
    return 17;
  }
  sys_cap_delete(mapping);
  sys_cap_delete(read_only);
  sys_cap_delete(frame);
  sys_cap_delete(context);
  return context_exists() ? 17 : 0;
}

// Destroying a process releases what it held.
static int test_process(void) {
  uint32_t context;
  uint32_t vspace;
  uint32_t cnode;
  if (create_context(&context) != SYS_OK ||
      sys_vspace_create(0, MEMORY_UNLIMITED, CAP_SLOT_ANY, &vspace) != SYS_OK ||
      sys_cnode_create(vspace, CAP_SLOT_ANY, &cnode) != SYS_OK ||
      sys_cap_copy(context, cnode, CAP_SLOT_ANY, 0, 0, NULL) != SYS_OK) {
    return 6;
  }
  sys_cap_delete(context);
  sys_cap_delete(cnode);
  if (!context_exists() || sys_vspace_destroy(vspace) != SYS_OK ||
      context_exists()) {
    return 7;
  }
  return 0;
}

static int test_channel(void) {
  uint32_t context;
  uint32_t end;
  uint32_t peer;
  uint32_t received;
  size_t length;
  size_t count;
  if (create_context(&context) != SYS_OK ||
      sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &end, &peer) !=
          SYS_OK) {
    return 8;
  }
  // Sending the same capability twice in a message fails and changes nothing.
  uint32_t twice[] = {context, context};
  if (sys_channel_write(end, NULL, 0, twice, 2) != SYS_ERR_INVALID_CAP ||
      sys_channel_write(end, NULL, 0, &context, 1) != SYS_OK ||
      !context_exists() ||
      sys_channel_read(peer, NULL, 0, &length, &received, 1, &count) !=
          SYS_OK ||
      count != 1 || !context_exists()) {
    return 9;
  }
  // An unread message is released with its channel.
  if (sys_channel_write(end, NULL, 0, &received, 1) != SYS_OK) {
    return 10;
  }
  sys_cap_delete(peer);
  if (context_exists() || create_context(&context) != SYS_OK) {
    return 11;
  }
  // The sender keeps capabilities which could not be sent.
  if (sys_channel_write(end, NULL, 0, &context, 1) != SYS_ERR_PEER_CLOSED ||
      !context_exists() || sys_cap_delete(context) != SYS_OK ||
      context_exists()) {
    return 12;
  }
  sys_cap_delete(end);
  return 0;
}

static struct test_device device;
static uint64_t reuse_addr;

static volatile uint32_t* device_register(unsigned offset) {
  return &device.regs[offset / 4];
}

// Make the device write one word, and return its result.
static uint32_t device_write(uint64_t device_addr) {
  *device_register(DEV_IOVA_LOW) = (uint32_t)device_addr;
  *device_register(DEV_IOVA_HIGH) = (uint32_t)(device_addr >> 32);
  *device_register(DEV_LENGTH) = sizeof(uint32_t);
  *device_register(DEV_ARM) = 1;
  __sync_synchronize();
  (void)*device_register(DEV_TRIGGER);
  __sync_synchronize();
  return *device_register(DEV_RESULT);
}

// Whether new allocations contain what the device writes, which would mean that
// it can reach memory which has been freed.
static bool reused(void) {
  uint32_t frames[REUSE_FRAMES];
  void* addresses[REUSE_FRAMES];
  bool found = false;
  for (unsigned i = 0; i < REUSE_FRAMES; ++i) {
    if (sys_frame_alloc(1, CAP_SLOT_ANY, &frames[i]) != SYS_OK ||
        vm_map(frames[i], 0, MAP_TO_END, PROT_READ, &addresses[i]) != SYS_OK) {
      return true;
    }
  }
  device_write(reuse_addr);
  for (unsigned i = 0; i < REUSE_FRAMES; ++i) {
    found |= *(volatile uint32_t*)addresses[i] != 0;
    sys_cap_delete(frames[i]);
    found |= vm_unmap(addresses[i], FRAME_SIZE) != SYS_OK;
  }
  return found;
}

static int test_device_accesses(void) {
  uint32_t context;
  uint32_t frame;
  uint32_t mapping;
  uint32_t read_only;
  uint64_t device_addr;
  uint64_t read_only_addr;
  void* buffer;
  if (create_context(&context) != SYS_OK ||
      sys_frame_alloc(2, CAP_SLOT_ANY, &frame) != SYS_OK ||
      vm_map(frame, 0, MAP_TO_END, PROT_READ | PROT_WRITE, &buffer) != SYS_OK ||
      sys_dma_map(context, frame, 0, MAP_TO_END, PROT_READ | PROT_WRITE,
                  CAP_SLOT_ANY, &mapping) != SYS_OK ||
      sys_dma_mapping_info(mapping, &device_addr) != SYS_OK ||
      sys_dma_map(context, frame, 0, MAP_TO_END, PROT_READ, CAP_SLOT_ANY,
                  &read_only) != SYS_OK ||
      sys_dma_mapping_info(read_only, &read_only_addr) != SYS_OK) {
    return 14;
  }
  // The second page is reached, and the device cannot go beyond it.
  volatile uint32_t* word = (volatile uint32_t*)((uint8_t*)buffer + FRAME_SIZE);
  if (device_write(read_only_addr + FRAME_SIZE) != RESULT_WRITE_FAILED ||
      *word != 0) {
    return 15;
  }
  device_write(device_addr + FRAME_SIZE);
  if (*word != WRITE_PATTERN || sys_cap_delete(read_only) != SYS_OK ||
      device_write(device_addr + 2 * FRAME_SIZE) != RESULT_WRITE_FAILED) {
    return 15;
  }
  // Mapping one page of a frame gives the device only that page.
  uint32_t part;
  uint64_t part_addr;
  *word = 0;
  if (sys_dma_map(context, frame, FRAME_SIZE, 2 * FRAME_SIZE, PROT_WRITE,
                  CAP_SLOT_ANY, &part) != SYS_ERR_INVALID_ARG ||
      sys_dma_map(context, frame, FRAME_SIZE, FRAME_SIZE, PROT_WRITE,
                  CAP_SLOT_ANY, &part) != SYS_OK ||
      sys_dma_mapping_info(part, &part_addr) != SYS_OK) {
    return 19;
  }
  device_write(part_addr);
  if (*word != WRITE_PATTERN ||
      device_write(part_addr + FRAME_SIZE) != RESULT_WRITE_FAILED ||
      sys_cap_delete(part) != SYS_OK ||
      device_write(part_addr) != RESULT_WRITE_FAILED) {
    return 19;
  }
  // The memory lasts for as long as the device can reach it, even once no
  // process can.
  reuse_addr = device_addr;
  if (sys_cap_delete(frame) != SYS_OK ||
      vm_unmap(buffer, 2 * FRAME_SIZE) != SYS_OK || reused() ||
      device_write(device_addr) == RESULT_WRITE_FAILED) {
    return 18;
  }
  // The device loses access with the mapping, and then with the context.
  if (sys_cap_delete(mapping) != SYS_OK ||
      device_write(device_addr + FRAME_SIZE) != RESULT_WRITE_FAILED ||
      sys_cap_delete(context) != SYS_OK ||
      device_write(device_addr + FRAME_SIZE) != RESULT_WRITE_FAILED) {
    return 16;
  }
  return 0;
}

static int test_device(void) {
  bool found;
  if (!test_device_open(DEVICE, DEV_IDENTITY,
                        PCI_COMMAND_MEMORY | PCI_COMMAND_BUS_MASTER, &device,
                        &found)) {
    return 13;
  }
  if (!found) {
    return 0;
  }
  int result = test_device_accesses();
  test_device_close(&device);
  if (result == 0) {
    log_line("systemtest: DMA device test passed");
  }
  return result;
}

// The process named pays for a context and for the tables which map memory in it, but
// not for the memory.
static int test_payer(void) {
  uint32_t payer;
  uint32_t context;
  uint32_t frame;
  uint32_t mapping;
  size_t before = memory_used(CAP_SLOT_VSPACE);
  if (sys_vspace_create(MIB, MIB, CAP_SLOT_ANY, &payer) != SYS_OK) {
    return 40;
  }
  size_t created = memory_used(CAP_SLOT_VSPACE);
  size_t idle = memory_used(payer);
  if (sys_dma_context_create(CAP_SLOT_PCI_BRIDGE, REQUESTER_ID, 64, payer,
                             CAP_SLOT_ANY, &context) != SYS_OK ||
      memory_used(payer) < idle + FRAME_SIZE ||
      memory_used(CAP_SLOT_VSPACE) != created) {
    return 41;
  }
  size_t with_context = memory_used(payer);
  if (sys_frame_alloc(1, CAP_SLOT_ANY, &frame) != SYS_OK ||
      sys_dma_map(context, frame, 0, MAP_TO_END, PROT_READ, CAP_SLOT_ANY,
                  &mapping) != SYS_OK ||
      memory_used(payer) != with_context + 2 * FRAME_SIZE ||
      memory_used(CAP_SLOT_VSPACE) - created < FRAME_SIZE) {
    return 42;
  }
  if (sys_cap_delete(mapping) != SYS_OK || sys_cap_delete(frame) != SYS_OK ||
      sys_cap_delete(context) != SYS_OK || memory_used(payer) != idle ||
      sys_vspace_destroy(payer) != SYS_OK ||
      memory_used(CAP_SLOT_VSPACE) != before) {
    return 43;
  }
  return 0;
}

int dma_test(void) {
  uint32_t slot;
  int err = create_context(&slot);
  if (err == SYS_ERR_INVALID_CAP) {
    return 0;  // No PCI.
  }
  if (err == SYS_ERR_UNSUPPORTED) {
    log_line("systemtest: DMA test skipped, as devices are not isolated");
    return 0;
  }
  if (err != SYS_OK) {
    return 1;
  }
  sys_cap_delete(slot);

  int (*const tests[])(void) = {test_arguments, test_references, test_rights,
                                test_process,   test_channel,    test_payer};
  for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
    int failed_step = tests[i]();
    if (failed_step != 0) {
      return failed_step;
    }
  }
  log_line("systemtest: DMA lifetime test passed");
  return test_device();
}
