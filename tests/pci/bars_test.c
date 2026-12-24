/* Test PCI 32-bit and 64-bit BAR window assignment and 64-bit log formatting.
 Run from the repository root:
 cc -std=c11 -Wall -Wextra -Werror -Itests/pci/include \
 -Iuserspace/libs/libmoss/include -Icommon/include \
 tests/pci/bars_test.c userspace/services/pcid/bars.c \
 userspace/libs/libmoss/src/log.c -o /tmp/bars_test && /tmp/bars_test
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <common/syscall.h>
#include "../../userspace/services/pcid/bars.h"

volatile uint8_t* config_space;

static uint8_t fake_config[4096];
static char last_log[DEBUG_LOG_MAX_BYTES + 1];

int sys_debug_log(const char* text, size_t length) {
  assert(length <= DEBUG_LOG_MAX_BYTES);
  memcpy(last_log, text, length);
  last_log[length] = '\0';
  return SYS_OK;
}

static void reset_config(void) {
  memset(fake_config, 0, sizeof(fake_config));
  config_space = fake_config;
  const struct pci_function fn = {.bus = 0, .device = 0, .function = 0};
  // Plain RAM reads back 0xffffffff when probed, so mark unused BARs as I/O.
  for (unsigned i = 0; i < BAR_COUNT; ++i) {
    config_write(fn, REG_BAR0 + i * 4, 0x1);
  }
}

int main(void) {
  const struct pci_function fn = {.bus = 0, .device = 0, .function = 0};
  struct bar_windows windows = {
      .mem32 =
          {
              .slot = CAP_SLOT_PCI_MEMORY,
              .start = 0x40000000ULL,
              .next = 0x40000000ULL,
              .end = 0x40002000ULL,
          },
      .mem64 =
          {
              .slot = CAP_SLOT_PCI_MEMORY64,
              .start = 0x400000000ULL,
              .next = 0x400000000ULL,
              .end = 0x400002000ULL,
          },
  };
  struct bars bars;

  // Mixed 32-bit, I/O, and 64-bit BARs use their respective windows.
  reset_config();
  config_write(fn, REG_BAR0 + 0 * 4, 0x0);      // 32-bit memory BAR
  config_write(fn, REG_BAR0 + 1 * 4, 0x1);      // I/O BAR (ignored)
  config_write(fn, REG_BAR0 + 2 * 4, 2u << 1);  // 64-bit memory BAR (uses 2+3)
  config_write(fn, REG_BAR0 + 3 * 4, 0x0);
  assert(bars_assign(fn, &windows, &bars));
  assert(bars.address[0] == 0x40000000ULL && bars.size[0] == 16 &&
         !bars.high[0]);
  assert(bars.size[1] == 0);
  assert(bars.address[2] == 0x400000000ULL && bars.size[2] == 16 &&
         bars.high[2]);
  assert(bars.size[3] == 0);
  assert(config_read(fn, REG_BAR0 + 0 * 4) == 0x40000000u);
  assert(config_read(fn, REG_BAR0 + 2 * 4) == 0x00000000u);
  assert(config_read(fn, REG_BAR0 + 3 * 4) == 0x00000004u);
  assert((config_read(fn, REG_COMMAND) & COMMAND_MEMORY) != 0);
  assert(strcmp(last_log, "pcid: 00:00.0 bar 2 at 0x400000000, 1 KiB") == 0);

  // When mem64 is full, a 64-bit BAR falls back to mem32.
  windows.mem64.next = windows.mem64.end;
  reset_config();
  config_write(fn, REG_BAR0 + 0 * 4, 2u << 1);
  assert(bars_assign(fn, &windows, &bars));
  assert(bars.address[0] == 0x40001000ULL && !bars.high[0]);
  assert(config_read(fn, REG_BAR0 + 0 * 4) == 0x40001000u);
  assert(config_read(fn, REG_BAR0 + 1 * 4) == 0x00000000u);
  assert(strcmp(last_log, "pcid: 00:00.0 bar 0 at 0x40001000, 1 KiB") == 0);

  // A 32-bit BAR never spills into mem64 even when mem64 has room.
  windows.mem64.next = windows.mem64.start;
  assert(windows.mem32.next == windows.mem32.end);
  reset_config();
  config_write(fn, REG_BAR0 + 0 * 4, 0x0);
  assert(!bars_assign(fn, &windows, &bars));
  assert((config_read(fn, REG_COMMAND) & COMMAND_MEMORY) == 0);
  assert(windows.mem64.next == windows.mem64.start);

  // Without a 64-bit window (slot == CAP_SLOT_NULL), 64-bit BARs use mem32.
  windows.mem32.next = windows.mem32.start;
  windows.mem64 = (struct bar_window){0};
  reset_config();
  config_write(fn, REG_BAR0 + 0 * 4, 2u << 1);
  assert(bars_assign(fn, &windows, &bars));
  assert(bars.address[0] == 0x40000000ULL && !bars.high[0]);

  puts("PCI BAR tests passed.");
  return 0;
}
