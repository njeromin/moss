#pragma once

#include <core/kmain.h>

// Discover the machine's IOMMUs and register the usable ones. Call once at boot,
// after memory management is ready and before any device is started. Failures
// are logged, not fatal: devices behind an unregistered IOMMU cannot get a DMA
// context, but it may still pass their accesses as firmware configured it.
void iommu_init(const struct device_discovery_info* discovery);
