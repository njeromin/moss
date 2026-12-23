#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <common/cpio.h>
#include <pci/devices.h>

// Start pcid, which finds PCI devices and starts drivers for them. Fails with
// SYS_ERR_NOT_FOUND if the machine has no PCI. Returns a syscall error code.
int pci_start(const void* dtb, const struct cpio_file* pcid, uint32_t* devices);

// Wait for the next device, and take over the channel to its driver. Returns false
// once pcid has finished, and closes the channel to it.
bool pci_next_device(uint32_t devices, struct pci_device* device,
                     uint32_t* channel);
