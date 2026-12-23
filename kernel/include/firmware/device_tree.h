#pragma once

#include <common/fdt_device.h>
#include <core/kmain.h>

typedef void (*device_tree_visit_fn)(const struct fdt_device* device,
                                     void* context);

// Visit every enabled device whose compatible list contains the given string.
// Devices without usable registers are logged and skipped. The device tree must
// already have been validated.
void device_tree_for_each(const struct device_discovery_info* discovery,
                          const char* compatible, device_tree_visit_fn visit,
                          void* context);
