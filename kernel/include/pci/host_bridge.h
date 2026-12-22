#pragma once

#include <core/kmain.h>
#include <memory/memory_range.h>

// Find the first PCI host bridge's configuration space, laid out as ECAM from
// bus zero. Returns NULL if there is none. The kernel does not access it: bus
// enumeration belongs to the userspace PCI service.
struct memory_range*
pci_find_config_space(const struct device_discovery_info* discovery);
