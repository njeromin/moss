#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <common/cpio.h>
#include <common/syscall.h>
#include <pci/devices.h>

// Start pcid, which enumerates PCI functions and reports them with their
// hardware capabilities (IRQ, read-only config space, BARs). Fails with
// SYS_ERR_NOT_FOUND if the machine has no PCI. Returns a syscall error code.
int pci_start(const void* dtb, const struct cpio_file* pcid, uint32_t* devices);

// Wait for the next PCI function reported by pcid. Returns false once pcid has
// finished, and closes the devices channel. On true, the caller owns caps[0..cap_count-1]
// and must call pci_reply() so pcid knows whether to enable bus mastering.
bool pci_next_request(uint32_t devices, struct pci_device_request* request,
                      uint32_t caps[CHANNEL_MAX_MESSAGE_CAPS],
                      size_t* cap_count);

// Reply to a request from pci_next_request().
int pci_reply(uint32_t devices, uint32_t id, int32_t status);

// Check whether a "vvvv:dddd[,vvvv:dddd...]" device_match string matches pci_id.
bool pci_match_id(const char* device_match, uint32_t pci_id);

// Load and start a PCI driver with its DMA context, hardware capabilities, and
// a new client channel. Takes ownership of caps[0..cap_count-1] even on failure.
int pci_start_driver(const struct pci_device_request* request,
                     const uint32_t* caps, size_t cap_count,
                     const struct cpio_file* binary, size_t memory_reserved,
                     size_t memory_limit, uint32_t* client_out);
