#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "config.h"

// Unassigned part of the host bridge's memory window, as physical addresses.
struct bar_window {
  uint64_t start;
  uint64_t next;
  uint64_t end;
};

#define BAR_COUNT 6

// Where a device's memory BARs are. The size of those it does not have is zero.
struct bars {
  uint64_t address[BAR_COUNT];
  uint64_t size[BAR_COUNT];
};

// Size and place a device's memory BARs, then let it respond to them. Each BAR
// gets whole pages, so it can be mapped without exposing another device. DMA and
// I/O port access are left disabled. Returns whether all of them fit.
bool bars_assign(struct pci_function at, struct bar_window* window,
                 struct bars* bars);
