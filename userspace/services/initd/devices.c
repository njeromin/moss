#include "devices.h"

#include <log.h>
#include <syscall.h>
#include <common/fdt.h>
#include <common/fdt_device.h>
#include <blk/client.h>
#include <fsd/client.h>
#include <services/clock.h>
#include <services/filesystem.h>
#include <services/partitions.h>
#include <services/pci.h>
#include <services/serial.h>
#include "mounts.h"

static const void* device_tree;
static const void* initramfs_data;
static size_t initramfs_length;

void devices_init(const void* dtb, const void* initramfs,
                  size_t initramfs_size) {
  device_tree = dtb;
  initramfs_data = initramfs;
  initramfs_length = initramfs_size;
}

bool devices_find_program(const char* name, struct cpio_file* file) {
  if (cpio_find(initramfs_data, initramfs_length, name, file) != 0) {
    log_line("initd: cannot find %s", name);
    return false;
  }
  return true;
}

const char* devices_boot_arguments(void) {
  struct fdt_node node;
  if (fdt_root(device_tree, &node) != 0 ||
      fdt_first_child(device_tree, &node, &node) != 0) {
    return NULL;
  }
  do {
    const char* arguments;
    size_t length;
    if (fdt_node_name_is(device_tree, &node, "chosen")) {
      return fdt_property_string(device_tree, &node, "bootargs", &arguments,
                                 &length) == 0
                 ? arguments
                 : NULL;
    }
  } while (fdt_next_sibling(device_tree, &node, &node) == 0);
  return NULL;
}

static uint32_t clock_handle(struct service_manager* manager) {
  struct service_resource* res =
      service_manager_find_resource(manager, "clock");
  return res != NULL ? res->handle : CAP_SLOT_NULL;
}

static void add_watched_resource(struct service_manager* manager,
                                 const char* kind, uint32_t channel,
                                 enum service_resource_mode mode,
                                 uint32_t wake, uint64_t wake_bit) {
  int err = sys_channel_bind(channel, SIGNAL_PEER_CLOSED, wake, wake_bit);
  if (err != SYS_OK) {
    log_line("initd: cannot watch %s driver (error -%u)", kind, (unsigned)-err);
    sys_cap_delete(channel);
    return;
  }
  if (!service_manager_add_resource(manager, kind, channel, mode, true, NULL)) {
    log_line("initd: cannot register %s resource", kind);
    sys_cap_delete(channel);
  }
}

// Use the filesystem on a partition, if it has one. The channel can also be to
// a whole disk. Takes it over.
static void use_partition(struct service_manager* manager, uint32_t number,
                          uint32_t disk) {
  const char* name;
  struct cpio_file driver;
  int status = filesystem_find(disk, &name);
  if (status != BLK_OK) {
    log_line("initd: cannot read partition %u (error -%u)", number,
             (unsigned)-status);
  } else if (name == NULL && number == BLK_WHOLE_DISK) {
    log_line("initd: disk has no known filesystem");
  } else if (name == NULL) {
    log_line("initd: partition %u has no known filesystem", number);
  }
  if (status != BLK_OK || name == NULL ||
      !devices_find_program(name, &driver)) {
    sys_cap_delete(disk);
    return;
  }
  uint32_t channel;
  int err = filesystem_start(disk, clock_handle(manager), &driver, &channel);
  if (err != SYS_OK) {
    log_line("initd: cannot start %s (error -%u)", name, (unsigned)-err);
    return;
  }
  // This also waits until the driver is ready, or has given up.
  struct fsd_attr attr;
  if (fsd_client_stat(channel, &attr) != FSD_SUCCESS) {
    fsd_client_close(channel);  // The driver has said why.
  } else {
    mounts_add(channel);
  }
}

static void use_disk(struct service_manager* manager, uint32_t disk) {
  struct blk_info info;
  int status = blk_get_info(disk, &info);
  if (status != BLK_OK) {
    log_line("initd: disk is not available (error -%u)", (unsigned)-status);
    sys_cap_delete(disk);
    return;
  }
  log_line("initd: disk has %u sectors", (unsigned)info.sectors);
  struct cpio_file partd;
  if (!devices_find_program("partd", &partd)) {
    sys_cap_delete(disk);
    return;
  }
  uint32_t partitions;
  int err = partitions_start(disk, &partd, &partitions);
  if (err != SYS_OK) {
    log_line("initd: cannot start partd (error -%u)", (unsigned)-err);
    return;
  }
  struct blk_partition partition;
  uint32_t channel;
  while (partitions_next(partitions, &partition, &channel)) {
    use_partition(manager, partition.number, channel);
  }
}

bool devices_start_dtb(const struct service_spec* spec,
                       struct service_manager* manager, uint32_t wake,
                       uint64_t wake_bit) {
  struct fdt_device device;
  if (fdt_find_device(device_tree, spec->device_match, &device) != 0) {
    return false;
  }
  struct cpio_file driver;
  if (!devices_find_program(spec->program, &driver)) {
    return false;
  }
  if (service_string_list_contains(&spec->provides, "clock")) {
    uint32_t date = CAP_SLOT_NULL;
    int err = clock_start(&device, &driver, &date);
    if (err != SYS_OK) {
      log_line("initd: cannot start %s (error -%u)", spec->program,
               (unsigned)-err);
      return false;
    }
    if (!service_manager_add_resource(manager, "clock", date,
                                      SERVICE_RESOURCE_COPY_RO, false, NULL)) {
      sys_cap_delete(date);
      return false;
    }
    return true;
  }
  if (service_string_list_contains(&spec->provides, "console")) {
    uint32_t control = CAP_SLOT_NULL;
    int err = serial_start_device(&device, &driver, &control);
    if (err != SYS_OK) {
      log_line("initd: cannot use a serial port (error -%u)", (unsigned)-err);
      return false;
    }
    add_watched_resource(manager, "console", control,
                         SERVICE_RESOURCE_CONNECTOR, wake, wake_bit);
    return true;
  }
  log_line("initd: unsupported device service %s", spec->name);
  return false;
}

bool devices_start_pci(const struct service_spec* spec,
                       struct service_manager* manager, uint32_t wake,
                       uint64_t wake_bit) {
  struct cpio_file pcid;
  if (!devices_find_program(spec->program, &pcid)) {
    return false;
  }
  uint32_t devices;
  int err = pci_start(device_tree, &pcid, &devices);
  if (err != SYS_OK) {
    if (err != SYS_ERR_NOT_FOUND) {
      log_line("initd: cannot start %s (error -%u)", spec->program,
               (unsigned)-err);
    }
    return false;
  }
  struct pci_device device;
  uint32_t channel;
  while (pci_next_device(devices, &device, &channel)) {
    if (device.kind == PCI_DEVICE_BLOCK) {
      use_disk(manager, channel);
    } else if (device.kind == PCI_DEVICE_RNG) {
      log_line("initd: found rng device (%04x)", device.requester_id);
      if (service_manager_find_resource(manager, "rng") == NULL) {
        if (!service_manager_add_resource(manager, "rng", channel,
                                          SERVICE_RESOURCE_NONE, false, NULL)) {
          sys_cap_delete(channel);
        }
      } else {
        sys_cap_delete(channel);
      }
    } else if (device.kind == PCI_DEVICE_CONSOLE) {
      log_line("initd: found console device (%04x)", device.requester_id);
      add_watched_resource(manager, "console", channel,
                           SERVICE_RESOURCE_CONNECTOR, wake, wake_bit);
    } else {
      sys_cap_delete(channel);
    }
  }
  return true;
}
