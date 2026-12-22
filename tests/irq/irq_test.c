/* Test interrupt lines against a model of a controller with level-triggered
 lines, as the RISC-V PLIC specification describes them. QEMU's PLIC does not
 repeat a line which is still active. Run from the repository root:
 cc -std=c11 -Wall -Wextra -Werror -Itests/dma/include -Ikernel/include \
 -Icommon/include tests/irq/irq_test.c kernel/irq/irq.c common/memory.c \
 -o /tmp/irq_test && /tmp/irq_test
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <common/syscall.h>
#include <memory/pmm.h>
#include <irq/driver.h>
#include <irq/irq.h>

#define LINES 95
#define LINE 34

static _Alignas(4096) unsigned char ram[16 * 4096];
static bool active[LINES + 1];     // Asserted by the device.
static bool requested[LINES + 1];  // Latched, and cannot be withdrawn.
static bool claimed[LINES + 1];
static bool unmasked[LINES + 1];
static unsigned signals;

static void update(uint32_t line) {
  if (active[line] && !claimed[line]) {
    requested[line] = true;
  }
}

static void model_mask(uint32_t line) {
  unmasked[line] = false;
}

static void model_unmask(uint32_t line) {
  unmasked[line] = true;
}

static uint32_t model_claim(void) {
  for (uint32_t line = 1; line <= LINES; ++line) {
    if (requested[line] && unmasked[line]) {
      requested[line] = false;
      claimed[line] = true;
      return line;
    }
  }
  return 0;
}

static void model_complete(uint32_t line) {
  assert(claimed[line]);
  claimed[line] = false;
  update(line);
}

static const struct irq_controller controller = {
    .ops =
        &(const struct irq_controller_ops){
            .mask = model_mask,
            .unmask = model_unmask,
            .claim = model_claim,
            .complete = model_complete,
        },
    .line_count = LINES,
};

static void set_active(uint32_t line, bool value) {
  active[line] = value;
  update(line);
}

// How often the notification is signalled, letting the CPU take interrupts.
static unsigned delivered(void) {
  signals = 0;
  for (int i = 0; i < 4; ++i) {
    irq_handle_external();
  }
  return signals;
}

void notification_retain(struct notification* notification) {
  ++notification->references;
}

void notification_release(struct notification* notification) {
  assert(notification->references != 0);
  --notification->references;
}

void notification_signal(struct notification* notification, uint64_t bits) {
  assert(notification->references != 0 && bits != 0);
  notification->bits |= bits;
  ++signals;
}

enum pmm_result pmm_alloc(size_t frames, uintptr_t* out) {
  assert(frames <= sizeof(ram) / 4096);
  *out = (uintptr_t)ram;
  return PMM_OK;
}

uintptr_t arch_phys_to_virt(uintptr_t phys) {
  return phys;
}

void device_tree_for_each(const struct device_discovery_info* discovery,
                          const char* compatible, device_tree_visit_fn visit,
                          void* context) {
  (void)discovery;
  (void)compatible;
  (void)visit;
  (void)context;
}

bool arch_interrupts_enabled(void) {
  return false;
}

void arch_interrupts_disable(void) {}

void arch_interrupts_enable(void) {}

void console_log(const char* subject, const char* format, ...) {
  (void)subject;
  (void)format;
}

void kpanic(const char* format, ...) {
  puts(format);
  abort();
}

int main(void) {
  struct notification first = {.references = 1};
  struct notification second = {.references = 1};
  struct irq* irq;
  assert(irq_all_lines().count == 0);
  assert(irq_controller_register(&controller));
  assert(!irq_controller_register(&controller));
  struct irq_range all = irq_all_lines();
  assert(all.first == 1 && all.count == LINES);

  struct irq_range slice;
  assert(irq_range_slice(all, LINES, 1, &slice));
  assert(!irq_range_slice(all, 0, 1, &slice));
  assert(!irq_range_slice(all, LINES, 2, &slice));
  assert(!irq_range_slice(all, LINES + 1, 1, &slice));
  assert(!irq_range_slice(all, UINT32_MAX, 2, &slice));
  assert(!irq_range_slice(all, 1, 0, &slice));

  // A line which nothing owns is silenced and still usable afterwards.
  unmasked[LINE] = true;
  set_active(LINE, true);
  assert(delivered() == 0 && !unmasked[LINE] && !claimed[LINE]);

  assert(irq_create(all, LINE, &irq) == SYS_OK);
  assert(irq_create(all, LINE, &irq) == SYS_ERR_BUSY);
  assert(irq_ack(irq) == SYS_ERR_INVALID_ARG);
  irq_bind(irq, &first, 4);
  assert(first.references == 2 && delivered() == 0);

  // Each acknowledgement allows one delivery for as long as the line is active.
  for (int i = 0; i < 3; ++i) {
    assert(irq_ack(irq) == SYS_OK && delivered() == 1 && delivered() == 0);
  }
  // Once the device has been handled, nothing is left over.
  set_active(LINE, false);
  assert(irq_ack(irq) == SYS_OK && delivered() == 0);
  assert(irq_ack(irq) == SYS_OK && delivered() == 0);

  // Rebinding while handling an interrupt affects only later ones.
  set_active(LINE, true);
  assert(delivered() == 1 && first.bits == 4);
  irq_bind(irq, &second, 8);
  assert(first.references == 1 && second.references == 2 && delivered() == 0);
  assert(irq_ack(irq) == SYS_OK && delivered() == 1 && second.bits == 8);

  irq_bind(irq, NULL, 0);
  assert(second.references == 1 && delivered() == 0);
  assert(!unmasked[LINE] && !claimed[LINE]);

  // Only the last reference frees the line, even while it is being handled.
  irq_bind(irq, &first, 4);
  assert(irq_ack(irq) == SYS_OK && delivered() == 1 && claimed[LINE]);
  irq_retain(irq);
  irq_release(irq);
  assert(claimed[LINE] && irq_create(all, LINE, &irq) == SYS_ERR_BUSY);
  irq_release(irq);
  assert(first.references == 1 && !unmasked[LINE] && !claimed[LINE]);
  assert(irq_create(all, LINE, &irq) == SYS_OK && delivered() == 0);
  irq_bind(irq, &second, 8);
  assert(irq_ack(irq) == SYS_OK && delivered() == 1);
  irq_release(irq);
  assert(second.references == 1);
  puts("Interrupt line tests passed.");
}
