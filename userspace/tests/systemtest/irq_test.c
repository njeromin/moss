#include "irq_test.h"

#include <log.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <syscall.h>
#include <common/fdt.h>
#include <common/fdt_pci.h>
#include "test_device.h"

#define DEVICE 2
#define DEVICE_ID 0x11e81234
#define PCI_INTERRUPT_PIN(config) (((config)[15] >> 8) & 0xff)

// Registers of edu, as word indices.
#define EDU_FACTORIAL (0x08 / 4)
#define EDU_STATUS (0x20 / 4)
#define EDU_STATUS_INTERRUPT 0x80
#define EDU_INTERRUPTS (0x24 / 4)
#define EDU_RAISE (0x60 / 4)
#define EDU_LOWER (0x64 / 4)
#define EDU_INTERRUPT_FACTORIAL 0x1

#define BIT 0x10u
#define OTHER_BIT 0x20u
#define SHORT_WAIT 10000000ULL
#define LONG_WAIT 2000000000ULL
#define ROUNDS 200

static struct test_device device;
static uint32_t line;
static uint32_t irq;
static uint32_t wake;

static bool fires(uint64_t expected) {
  uint64_t bits;
  return sys_notification_wait(wake, LONG_WAIT, &bits) == SYS_OK &&
         bits == expected;
}

static bool silent(void) {
  return sys_notification_wait(wake, SHORT_WAIT, NULL) == SYS_ERR_TIMED_OUT;
}

static void raise(void) {
  device.regs[EDU_RAISE] = 2;
  (void)device.regs[EDU_INTERRUPTS];
}

static void lower(void) {
  device.regs[EDU_LOWER] = device.regs[EDU_INTERRUPTS];
  (void)device.regs[EDU_INTERRUPTS];
}

static bool create(void) {
  return sys_irq_create(CAP_SLOT_IRQ_LINES, line, 0, CAP_SLOT_ANY, &irq) ==
         SYS_OK;
}

static bool taken(void) {
  uint32_t slot;
  int err = sys_irq_create(CAP_SLOT_IRQ_LINES, line, 0, CAP_SLOT_ANY, &slot);
  if (err == SYS_OK) {
    sys_cap_delete(slot);
  }
  return err == SYS_ERR_BUSY;
}

static int test_ranges(uint32_t first, uint32_t count) {
  uint32_t lines;
  uint32_t slot;
  if (sys_irq_range_slice(CAP_SLOT_IRQ_LINES, 0, 1, CAP_SLOT_ANY, &slot) !=
          SYS_ERR_INVALID_ARG ||
      sys_irq_range_slice(CAP_SLOT_IRQ_LINES, first, 0, CAP_SLOT_ANY, &slot) !=
          SYS_ERR_INVALID_ARG ||
      sys_irq_range_slice(CAP_SLOT_IRQ_LINES, first, UINT32_MAX, CAP_SLOT_ANY,
                          &slot) != SYS_ERR_INVALID_ARG ||
      sys_irq_range_slice(CAP_SLOT_VSPACE, first, 1, CAP_SLOT_ANY, &slot) !=
          SYS_ERR_INVALID_CAP ||
      sys_irq_range_slice(CAP_SLOT_IRQ_LINES, first, count, CAP_SLOT_ANY,
                          &lines) != SYS_OK) {
    return 2;
  }
  // A slice gives no access to the lines around it.
  if (sys_irq_create(lines, first - 1, 0, CAP_SLOT_ANY, &slot) !=
          SYS_ERR_INVALID_ARG ||
      sys_irq_create(lines, first + count, 0, CAP_SLOT_ANY, &slot) !=
          SYS_ERR_INVALID_ARG ||
      sys_irq_range_slice(lines, first, count + 1, CAP_SLOT_ANY, &slot) !=
          SYS_ERR_INVALID_ARG ||
      sys_irq_range_slice(lines, first - 1, 2, CAP_SLOT_ANY, &slot) !=
          SYS_ERR_INVALID_ARG ||
      sys_irq_create(lines, first + count - 1, 0, CAP_SLOT_ANY, &slot) !=
          SYS_OK ||
      sys_cap_delete(slot) != SYS_OK || sys_cap_delete(lines) != SYS_OK) {
    return 3;
  }
  return 0;
}

// A line has one owner, until every capability to it is gone, unless every
// owner uses IRQ_SHARED.
static int test_ownership(void) {
  uint32_t copy;
  uint32_t other;
  uint32_t vspace;
  uint32_t cnode;
  if (sys_irq_create(CAP_SLOT_IRQ_LINES, line, ~0u, CAP_SLOT_ANY, &other) !=
          SYS_ERR_INVALID_ARG ||
      !create() || !taken() ||
      sys_irq_create(CAP_SLOT_IRQ_LINES, line, IRQ_SHARED, CAP_SLOT_ANY,
                     &other) != SYS_ERR_BUSY ||
      sys_cap_copy(irq, CAP_SLOT_CNODE, CAP_SLOT_ANY, 0, &copy) != SYS_OK ||
      sys_cap_delete(irq) != SYS_OK || !taken() ||
      sys_cap_delete(copy) != SYS_OK || taken()) {
    return 4;
  }
  // Shared owners coexist, but exclusive creation is rejected until all go.
  if (sys_irq_create(CAP_SLOT_IRQ_LINES, line, IRQ_SHARED, CAP_SLOT_ANY,
                     &irq) != SYS_OK ||
      !taken() ||
      sys_irq_create(CAP_SLOT_IRQ_LINES, line, IRQ_SHARED, CAP_SLOT_ANY,
                     &other) != SYS_OK ||
      sys_cap_delete(irq) != SYS_OK || !taken() ||
      sys_cap_delete(other) != SYS_OK || taken()) {
    return 4;
  }
  // An interrupt which cannot be stored is released.
  if (sys_irq_create(CAP_SLOT_IRQ_LINES, line, 0, CAP_SLOT_CNODE, NULL) !=
          SYS_ERR_ALREADY_MAPPED ||
      taken()) {
    return 5;
  }
  if (!create() ||
      sys_vspace_create(0, MEMORY_UNLIMITED, CAP_SLOT_ANY, &vspace) != SYS_OK ||
      sys_cnode_create(vspace, CAP_SLOT_ANY, &cnode) != SYS_OK ||
      sys_cap_copy(irq, cnode, CAP_SLOT_ANY, 0, NULL) != SYS_OK) {
    return 6;
  }
  sys_cap_delete(irq);
  sys_cap_delete(cnode);
  if (!taken() || sys_vspace_destroy(vspace) != SYS_OK || taken()) {
    return 7;
  }
  // Interrupts would be lost without a notification.
  if (!create() || sys_irq_ack(irq) != SYS_ERR_INVALID_ARG ||
      sys_irq_bind(irq, wake, 0) != SYS_ERR_INVALID_ARG ||
      sys_irq_bind(irq, CAP_SLOT_VSPACE, BIT) != SYS_ERR_INVALID_CAP ||
      sys_irq_bind(irq, wake, BIT) != SYS_OK || sys_irq_ack(irq) != SYS_OK ||
      sys_irq_bind(irq, CAP_SLOT_NULL, 0) != SYS_OK ||
      sys_irq_ack(irq) != SYS_ERR_INVALID_ARG ||
      sys_cap_delete(irq) != SYS_OK) {
    return 8;
  }
  return 0;
}

static int test_delivery(void) {
  if (!create() || sys_irq_bind(irq, wake, BIT) != SYS_OK) {
    return 10;
  }
  // Nothing arrives before the first acknowledgement.
  raise();
  if (!silent() || sys_irq_ack(irq) != SYS_OK || !fires(BIT)) {
    return 11;
  }
  // It fires once, even though the device is still interrupting.
  if (!silent()) {
    return 12;
  }
  // Once handled, acknowledging it does not repeat it.
  lower();
  if (sys_irq_ack(irq) != SYS_OK || !silent()) {
    return 13;
  }
  // One which arrives while another is being handled is delivered afterwards.
  // QEMU's PLIC only notices a line being raised, so unlike real ones it would
  // not repeat an interrupt which was never lowered.
  raise();
  if (!fires(BIT)) {
    return 14;
  }
  lower();
  raise();
  if (!silent() || sys_irq_ack(irq) != SYS_OK || !fires(BIT)) {
    return 14;
  }
  lower();
  if (sys_irq_ack(irq) != SYS_OK || !silent()) {
    return 15;
  }
  return 0;
}

// The device raises these by itself, usually while this thread is asleep.
static int test_sleeping(void) {
  device.regs[EDU_STATUS] = EDU_STATUS_INTERRUPT;
  for (unsigned i = 0; i < ROUNDS; ++i) {
    device.regs[EDU_FACTORIAL] = 5;
    if (!fires(BIT) || device.regs[EDU_INTERRUPTS] != EDU_INTERRUPT_FACTORIAL ||
        device.regs[EDU_FACTORIAL] != 120) {
      return 16;
    }
    lower();
    if (sys_irq_ack(irq) != SYS_OK) {
      return 17;
    }
  }
  device.regs[EDU_STATUS] = 0;
  return 0;
}

// Releasing a line which is being handled leaves it usable by the next owner.
static int test_release(void) {
  raise();
  if (!fires(BIT) || sys_cap_delete(irq) != SYS_OK) {
    return 18;
  }
  lower();
  if (!create() || sys_irq_bind(irq, wake, OTHER_BIT) != SYS_OK) {
    return 18;
  }
  raise();
  if (!silent() || sys_irq_ack(irq) != SYS_OK || !fires(OTHER_BIT)) {
    return 18;
  }
  // The same goes for unbinding.
  if (sys_irq_bind(irq, CAP_SLOT_NULL, 0) != SYS_OK) {
    return 19;
  }
  lower();
  raise();
  if (!silent() || sys_irq_bind(irq, wake, BIT) != SYS_OK || !silent() ||
      sys_irq_ack(irq) != SYS_OK || !fires(BIT)) {
    return 19;
  }
  lower();
  sys_cap_delete(irq);
  return 0;
}

// Every enabled sharer is notified, and the line stays held until all ack,
// unbind or disappear.
static int test_shared(void) {
  uint32_t other;
  if (sys_irq_create(CAP_SLOT_IRQ_LINES, line, IRQ_SHARED, CAP_SLOT_ANY,
                     &irq) != SYS_OK ||
      sys_irq_create(CAP_SLOT_IRQ_LINES, line, IRQ_SHARED, CAP_SLOT_ANY,
                     &other) != SYS_OK ||
      sys_irq_bind(irq, wake, BIT) != SYS_OK ||
      sys_irq_bind(other, wake, OTHER_BIT) != SYS_OK ||
      sys_irq_ack(irq) != SYS_OK || sys_irq_ack(other) != SYS_OK) {
    return 20;
  }
  raise();
  if (!fires(BIT | OTHER_BIT)) {
    return 21;
  }
  lower();
  raise();
  // Acking only one owner (even twice) does not complete the line.
  if (sys_irq_ack(irq) != SYS_OK || !silent() || sys_irq_ack(irq) != SYS_OK ||
      !silent() || sys_irq_ack(other) != SYS_OK || !fires(BIT | OTHER_BIT)) {
    return 22;
  }
  // Unbinding the second owner while it holds a pending ack unblocks the line.
  lower();
  raise();
  if (sys_irq_ack(irq) != SYS_OK || !silent() ||
      sys_irq_bind(other, CAP_SLOT_NULL, 0) != SYS_OK || !fires(BIT)) {
    return 23;
  }
  // Re-binding and then deleting the second owner also unblocks the line.
  lower();
  if (sys_irq_bind(other, wake, OTHER_BIT) != SYS_OK ||
      sys_irq_ack(other) != SYS_OK || sys_irq_ack(irq) != SYS_OK) {
    return 24;
  }
  raise();
  if (!fires(BIT | OTHER_BIT)) {
    return 24;
  }
  lower();
  raise();
  if (sys_irq_ack(irq) != SYS_OK || !silent() ||
      sys_cap_delete(other) != SYS_OK || !fires(BIT)) {
    return 25;
  }
  lower();
  if (sys_cap_delete(irq) != SYS_OK || taken()) {
    return 26;
  }
  return 0;
}

int irq_test(const void* dtb) {
  uint32_t slot;
  struct fdt_node bridge;
  uint32_t first;
  uint32_t count;
  int err = sys_irq_range_slice(CAP_SLOT_IRQ_LINES, 1, 1, CAP_SLOT_ANY, &slot);
  if (err == SYS_ERR_INVALID_CAP ||
      fdt_find_compatible(dtb, "pci-host-ecam-generic", &bridge) != 0) {
    log_line("systemtest: interrupt test skipped");
    return 0;
  }
  if (err != SYS_OK || sys_cap_delete(slot) != SYS_OK ||
      fdt_pci_interrupt_range(dtb, &bridge, &first, &count) != 0 ||
      sys_notification_create(CAP_SLOT_ANY, &wake) != SYS_OK) {
    return 1;
  }
  line = first;
  int failed_step = test_ranges(first, count);
  if (failed_step == 0) {
    failed_step = test_ownership();
  }
  if (failed_step != 0) {
    return failed_step;
  }
  log_line("systemtest: interrupt ownership test passed");

  bool found;
  if (!test_device_open(DEVICE, DEVICE_ID, PCI_COMMAND_MEMORY, &device,
                        &found)) {
    return 9;
  }
  if (found) {
    if (fdt_pci_interrupt_line(dtb, &bridge, DEVICE,
                               PCI_INTERRUPT_PIN(device.config), &line) != 0) {
      return 9;
    }
    int (*const tests[])(void) = {test_delivery, test_sleeping, test_release,
                                  test_shared};
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
      failed_step = tests[i]();
      if (failed_step != 0) {
        return failed_step;
      }
    }
    test_device_close(&device);
    log_line("systemtest: interrupt delivery test passed");
  }
  sys_cap_delete(wake);
  return 0;
}
