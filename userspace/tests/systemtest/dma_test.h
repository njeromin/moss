#pragma once

// Exercise DMA contexts, with real device accesses if QEMU's iommu-testdev is at
// PCI address 00:01.0. Run before pcid, which expects to own the PCI bus. Skips
// machines where contexts are not available. Returns zero or the failing step.
int dma_test(void);
