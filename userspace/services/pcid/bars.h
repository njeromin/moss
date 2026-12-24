#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "config.h"

// Unassigned part of a host bridge memory window, as physical addresses.
struct bar_window {
  uint32_t slot;  // CAP_SLOT_NULL if the bridge has no such window.
  uint64_t start;
  uint64_t next;
  uint64_t end;
};

struct bar_windows {
  struct bar_window mem32;
  struct bar_window mem64;
};

#define BAR_COUNT 6

// Where a device's memory BARs are. The size of those it does not have is zero.
struct bars {
  uint64_t address[BAR_COUNT];
  uint64_t size[BAR_COUNT];
  bool high[BAR_COUNT];  // Placed in mem64 rather than mem32.
};

// Size and place a device's memory BARs, then let it respond to them. Each BAR
// gets whole pages, so it can be mapped without exposing another device. DMA and
// I/O port access are left disabled. Returns whether all of them fit.
bool bars_assign(struct pci_function at, struct bar_windows* windows,
                 struct bars* bars);
