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
#include <memory/budget.h>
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
static size_t live_allocs;
static bool fail_alloc;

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

int budget_cache_init(struct budget_cache* cache, size_t item_size) {
  cache->layout.item_size = item_size;
  return 0;
}

void* budget_zalloc(struct memory_budget* budget, struct budget_cache* cache) {
  (void)budget;
  if (fail_alloc) {
    return NULL;
  }
  void* item = calloc(1, cache->layout.item_size);
  assert(item != NULL);
  ++live_allocs;
  return item;
}

int budget_free(struct memory_budget* budget, struct budget_cache* cache,
                void* item) {
  (void)budget;
  (void)cache;
  assert(live_allocs != 0 && item != NULL);
  --live_allocs;
  free(item);
  return 0;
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

static void test_shared(struct irq_range all) {
  struct notification first = {.references = 1};
  struct notification second = {.references = 1};
  struct irq* a = NULL;
  struct irq* b = NULL;
  struct irq* c = NULL;

  // Invalid flags are rejected.
  assert(irq_create(NULL, all, LINE, ~0u, &a) == SYS_ERR_INVALID_ARG);

  // Exclusive and shared owners cannot mix.
  assert(irq_create(NULL, all, LINE, 0, &a) == SYS_OK);
  assert(irq_create(NULL, all, LINE, IRQ_SHARED, &b) == SYS_ERR_BUSY);
  irq_release(a);

  assert(irq_create(NULL, all, LINE, IRQ_SHARED, &a) == SYS_OK);
  assert(irq_create(NULL, all, LINE, 0, &b) == SYS_ERR_BUSY);

  // Out-of-memory fails cleanly without disturbing existing owners.
  fail_alloc = true;
  assert(irq_create(NULL, all, LINE, IRQ_SHARED, &b) == SYS_ERR_NO_MEM);
  fail_alloc = false;

  assert(irq_create(NULL, all, LINE, IRQ_SHARED, &b) == SYS_OK);

  // Binding a second handle without acking it does not deliver to it or block
  // the first handle.
  set_active(LINE, true);
  irq_bind(a, &first, 4);
  irq_bind(b, &second, 8);
  assert(delivered() == 0);
  assert(irq_ack(a) == SYS_OK && delivered() == 1);
  assert(first.bits == 4 && second.bits == 0 && claimed[LINE]);
  first.bits = 0;

  // Acking b enables it for subsequent deliveries, without completing a's
  // in-service interrupt early.
  assert(irq_ack(b) == SYS_OK && claimed[LINE] && delivered() == 0);
  assert(irq_ack(a) == SYS_OK && delivered() == 2);
  assert(first.bits == 4 && second.bits == 8 && claimed[LINE]);
  first.bits = 0;
  second.bits = 0;

  // Both must acknowledge before the line is completed; double-acking one
  // cannot satisfy the other's pending ack.
  assert(irq_ack(a) == SYS_OK && claimed[LINE] && delivered() == 0);
  assert(irq_ack(a) == SYS_OK && claimed[LINE] && delivered() == 0);
  assert(irq_ack(b) == SYS_OK && delivered() == 2);
  assert(first.bits == 4 && second.bits == 8 && claimed[LINE]);
  first.bits = 0;
  second.bits = 0;

  // Unbinding one owner while it holds a pending ack completes the line for
  // the remaining enabled owner without masking it.
  assert(irq_ack(a) == SYS_OK && claimed[LINE] && delivered() == 0);
  irq_bind(b, NULL, 0);
  assert(second.references == 1 && unmasked[LINE] && !claimed[LINE]);
  assert(delivered() == 1 && first.bits == 4 && second.bits == 0);
  first.bits = 0;

  // Re-enabling b and then releasing it while holding a pending ack also
  // completes the line for a.
  irq_bind(b, &second, 8);
  assert(irq_ack(b) == SYS_OK && claimed[LINE] && delivered() == 0);
  assert(irq_ack(a) == SYS_OK && delivered() == 2);
  first.bits = 0;
  second.bits = 0;
  assert(irq_ack(a) == SYS_OK && claimed[LINE] && delivered() == 0);
  irq_release(b);
  assert(second.references == 1 && unmasked[LINE] && !claimed[LINE]);
  assert(delivered() == 1 && first.bits == 4);
  first.bits = 0;

  // If an unbound owner remains after the last enabled owner leaves, the line
  // is masked and completed.
  assert(irq_create(NULL, all, LINE, IRQ_SHARED, &c) == SYS_OK);
  irq_release(a);
  assert(first.references == 1 && !unmasked[LINE] && !claimed[LINE]);
  assert(irq_create(NULL, all, LINE, 0, &a) == SYS_ERR_BUSY);
  irq_release(c);

  // Once every shared handle is gone, exclusive creation succeeds again.
  set_active(LINE, false);
  assert(irq_create(NULL, all, LINE, 0, &a) == SYS_OK);
  irq_release(a);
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

  assert(irq_create(NULL, all, LINE, 0, &irq) == SYS_OK);
  assert(irq_create(NULL, all, LINE, 0, &irq) == SYS_ERR_BUSY);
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
  assert(claimed[LINE] && irq_create(NULL, all, LINE, 0, &irq) == SYS_ERR_BUSY);
  irq_release(irq);
  assert(first.references == 1 && !unmasked[LINE] && !claimed[LINE]);
  assert(irq_create(NULL, all, LINE, 0, &irq) == SYS_OK && delivered() == 0);
  irq_bind(irq, &second, 8);
  assert(irq_ack(irq) == SYS_OK && delivered() == 1);
  irq_release(irq);
  assert(second.references == 1);

  test_shared(all);
  assert(live_allocs == 0);
  puts("Interrupt line tests passed.");
}
