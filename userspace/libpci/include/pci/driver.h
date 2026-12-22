#pragma once

// What pcid gives a driver: everything for its own device, and nothing else.

// DMA context of the device. Bus mastering is already enabled.
#define PCI_DRIVER_SLOT_DMA 4
// The device's wired interrupt.
#define PCI_DRIVER_SLOT_IRQ 5
// Read-only memory range with the device's configuration space. It is read-only
// because it also controls where the registers are and whether DMA is allowed.
#define PCI_DRIVER_SLOT_CONFIG 6
// Channel to the driver's client.
#define PCI_DRIVER_SLOT_CLIENT 7
// Memory range of BAR 0, followed by those of the other BARs. Slots of BARs which
// the device does not have are empty.
#define PCI_DRIVER_SLOT_BAR0 8
