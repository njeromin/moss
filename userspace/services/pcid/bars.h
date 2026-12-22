#pragma once

#include <stdint.h>
#include "config.h"

// Unassigned part of the host bridge's memory window, as physical addresses.
struct bar_window {
  uint64_t next;
  uint64_t end;
};

// Size and place a device's memory BARs, then let it respond to them. Each BAR
// gets whole pages, so it can be mapped without exposing another device. DMA and
// I/O port access are left disabled.
void bars_assign(struct pci_function at, struct bar_window* window);
