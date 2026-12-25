#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <common/cpio.h>
#include <services/config.h>
#include <services/manager.h>

void devices_init(const void* dtb, const void* initramfs,
                  size_t initramfs_size);

// Find a program binary in the initramfs, logging if missing.
bool devices_find_program(const char* name, struct cpio_file* file);

// Get what the boot loader was told to pass on, or NULL.
const char* devices_boot_arguments(void);

// Start a DTB-matched hardware driver service and register its resource(s).
bool devices_start_dtb(const struct service_spec* spec,
                       struct service_manager* manager, uint32_t wake,
                       uint64_t wake_bit);

// Start the PCI bus manager and register/mount discovered devices.
bool devices_start_pci(const struct service_spec* spec,
                       struct service_manager* manager, uint32_t wake,
                       uint64_t wake_bit);
