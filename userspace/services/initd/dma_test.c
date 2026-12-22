#include "dma_test.h"

#include <log.h>
#include <stdbool.h>
#include <stdint.h>
#include <syscall.h>

// PCI address 00:01.0.
#define REQUESTER_ID (1u << 3)
#define CONFIG_OFFSET ((size_t)REQUESTER_ID << 12)

// Free addresses in initd.
#define BUFFER_VADDR 0x11000000ULL
#define SECOND_BUFFER_VADDR 0x11010000ULL
#define CONFIG_VADDR 0x11020000ULL
#define REGS_VADDR 0x11030000ULL

// PCI configuration registers.
#define PCI_IDENTITY 0x00
#define PCI_COMMAND 0x04
#define PCI_COMMAND_MEMORY_AND_MASTER 0x6
#define PCI_BAR0 0x10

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
                                CAP_SLOT_ANY, slot);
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
  if (sys_dma_context_create(CAP_SLOT_PCI_BRIDGE, 0x10000, 64, CAP_SLOT_ANY,
                             &slot) != SYS_ERR_INVALID_ARG ||
      sys_dma_context_create(CAP_SLOT_PCI_BRIDGE, REQUESTER_ID, 0, CAP_SLOT_ANY,
                             &slot) != SYS_ERR_INVALID_ARG ||
      sys_dma_context_create(CAP_SLOT_PCI_BRIDGE, REQUESTER_ID, 65,
                             CAP_SLOT_ANY, &slot) != SYS_ERR_INVALID_ARG ||
      sys_dma_context_create(CAP_SLOT_VSPACE, REQUESTER_ID, 64, CAP_SLOT_ANY,
                             &slot) != SYS_ERR_INVALID_CAP) {
    return 1;
  }
  // A context which cannot be stored is destroyed.
  if (sys_dma_context_create(CAP_SLOT_PCI_BRIDGE, REQUESTER_ID, 64,
                             CAP_SLOT_CNODE, &slot) != SYS_ERR_ALREADY_MAPPED ||
      context_exists()) {
    return 2;
  }
  return 0;
}

// Copies and buffers each keep a context alive.
static int test_references(void) {
  uint32_t context;
  uint32_t copy;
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
  if (!context_exists() ||
      sys_dma_buffer_alloc(copy, 1, 1, BUFFER_VADDR, CAP_SLOT_ANY, &first) !=
          SYS_OK ||
      sys_dma_buffer_alloc(copy, FRAME_SIZE, FRAME_SIZE, SECOND_BUFFER_VADDR,
                           CAP_SLOT_ANY, &second) != SYS_OK) {
    return 4;
  }
  sys_cap_delete(copy);
  if (!context_exists() || sys_dma_buffer_free(first) != SYS_OK ||
      sys_dma_buffer_free(first) != SYS_ERR_INVALID_CAP || !context_exists() ||
      sys_cap_delete(second) != SYS_OK || context_exists()) {
    return 5;
  }
  return 0;
}

// Destroying a process releases what it held.
static int test_process(void) {
  uint32_t context;
  uint32_t vspace;
  uint32_t cnode;
  if (create_context(&context) != SYS_OK ||
      sys_vspace_create(CAP_SLOT_ANY, &vspace) != SYS_OK ||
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

static volatile uint32_t* device_register(unsigned offset) {
  return (volatile uint32_t*)(REGS_VADDR + offset);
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

static int test_device_accesses(void) {
  uint32_t context;
  uint32_t buffer;
  uint64_t device_addr;
  if (create_context(&context) != SYS_OK ||
      sys_dma_buffer_alloc(context, 2 * FRAME_SIZE, FRAME_SIZE, BUFFER_VADDR,
                           CAP_SLOT_ANY, &buffer) != SYS_OK ||
      sys_dma_buffer_info(buffer, &device_addr) != SYS_OK) {
    return 14;
  }
  // The second page is reached, and the device cannot go beyond it.
  volatile uint32_t* word = (volatile uint32_t*)(BUFFER_VADDR + FRAME_SIZE);
  device_write(device_addr + FRAME_SIZE);
  if (*word != WRITE_PATTERN ||
      device_write(device_addr + 2 * FRAME_SIZE) != RESULT_WRITE_FAILED) {
    return 15;
  }
  // The device loses access with the buffer, and then with the context.
  if (sys_dma_buffer_free(buffer) != SYS_OK ||
      device_write(device_addr + FRAME_SIZE) != RESULT_WRITE_FAILED ||
      sys_cap_delete(context) != SYS_OK ||
      device_write(device_addr + FRAME_SIZE) != RESULT_WRITE_FAILED) {
    return 16;
  }
  return 0;
}

static int test_device(void) {
  volatile uint32_t* config = (volatile uint32_t*)CONFIG_VADDR;
  uint32_t config_page;
  uint32_t regs_page;
  size_t bar;
  if (sys_memory_range_slice(CAP_SLOT_PCI_CONFIG, CONFIG_OFFSET, FRAME_SIZE,
                             CAP_SLOT_ANY, &config_page) != SYS_OK ||
      sys_vspace_map(CAP_SLOT_VSPACE, config_page, CONFIG_VADDR,
                     PROT_READ | PROT_WRITE) != SYS_OK) {
    return 13;
  }
  int result = 0;
  if (config[PCI_IDENTITY / 4] == DEV_IDENTITY) {
    if (sys_memory_range_info(CAP_SLOT_PCI_MEMORY, MEMORY_RANGE_DEVICE_ADDRESS,
                              &bar) != SYS_OK ||
        sys_memory_range_slice(CAP_SLOT_PCI_MEMORY, 0, FRAME_SIZE, CAP_SLOT_ANY,
                               &regs_page) != SYS_OK ||
        sys_vspace_map(CAP_SLOT_VSPACE, regs_page, REGS_VADDR,
                       PROT_READ | PROT_WRITE) != SYS_OK) {
      return 13;
    }
    config[PCI_BAR0 / 4] = (uint32_t)bar;
    config[PCI_COMMAND / 4] = PCI_COMMAND_MEMORY_AND_MASTER;
    __sync_synchronize();
    result = test_device_accesses();
    // Leave the device as it was for pcid.
    config[PCI_COMMAND / 4] = 0;
    config[PCI_BAR0 / 4] = 0;
    sys_vspace_unmap(CAP_SLOT_VSPACE, REGS_VADDR, FRAME_SIZE);
    sys_cap_delete(regs_page);
    if (result == 0) {
      log_line("initd: DMA device test passed");
    }
  }
  sys_vspace_unmap(CAP_SLOT_VSPACE, CONFIG_VADDR, FRAME_SIZE);
  sys_cap_delete(config_page);
  return result;
}

int dma_test(void) {
  uint32_t slot;
  int err = create_context(&slot);
  if (err == SYS_ERR_INVALID_CAP) {
    return 0;  // No PCI.
  }
  if (err == SYS_ERR_UNSUPPORTED) {
    log_line("initd: DMA test skipped, as devices are not isolated");
    return 0;
  }
  if (err != SYS_OK) {
    return 1;
  }
  sys_cap_delete(slot);

  int (*const tests[])(void) = {test_arguments, test_references, test_process,
                                test_channel};
  for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
    int failed_step = tests[i]();
    if (failed_step != 0) {
      return failed_step;
    }
  }
  log_line("initd: DMA lifetime test passed");
  return test_device();
}
