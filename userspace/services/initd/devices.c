#include "devices.h"

#include <log.h>
#include <string.h>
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

static bool find_child_named(const void* dtb, const struct fdt_node* parent,
                             const char* name, size_t len,
                             struct fdt_node* child) {
  if (fdt_first_child(dtb, parent, child) != 0) {
    return false;
  }
  do {
    const char* node_name;
    size_t node_len;
    if (fdt_node_name(dtb, child, &node_name, &node_len) == 0 &&
        node_len == len && memcmp(node_name, name, len) == 0) {
      return true;
    }
  } while (fdt_next_sibling(dtb, child, child) == 0);
  return false;
}

static bool find_node_by_path(const void* dtb, const char* path, size_t len,
                              struct fdt_node* out) {
  if (len == 0 || path[0] != '/' || fdt_root(dtb, out) != 0) {
    return false;
  }
  size_t pos = 1;
  while (pos < len) {
    size_t start = pos;
    while (pos < len && path[pos] != '/') {
      ++pos;
    }
    if (pos > start &&
        !find_child_named(dtb, out, path + start, pos - start, out)) {
      return false;
    }
    ++pos;
  }
  return true;
}

// Resolve /chosen/stdout-path (with optional ":baud" suffix and /aliases
// lookup) to its device tree node.
static bool find_stdout_node(const void* dtb, struct fdt_node* out) {
  struct fdt_node chosen;
  if (fdt_root(dtb, &chosen) != 0 ||
      !find_child_named(dtb, &chosen, "chosen", 6, &chosen)) {
    return false;
  }
  const char* path;
  size_t len;
  if (fdt_property_string(dtb, &chosen, "stdout-path", &path, &len) != 0 ||
      len == 0) {
    return false;
  }
  for (size_t i = 0; i < len; ++i) {
    if (path[i] == ':') {
      len = i;
      break;
    }
  }
  if (len == 0) {
    return false;
  }
  if (path[0] == '/') {
    return find_node_by_path(dtb, path, len, out);
  }
  // Alias form (e.g. "serial0"): resolve via /aliases/<alias>.
  struct fdt_node aliases;
  if (fdt_root(dtb, &aliases) != 0 ||
      !find_child_named(dtb, &aliases, "aliases", 7, &aliases)) {
    return false;
  }
  char alias[64];
  if (len >= sizeof(alias)) {
    return false;
  }
  memcpy(alias, path, len);
  alias[len] = '\0';
  const char* target;
  size_t target_len;
  if (fdt_property_string(dtb, &aliases, alias, &target, &target_len) != 0) {
    return false;
  }
  return find_node_by_path(dtb, target, target_len, out);
}

struct console_match {
  bool has_stdout;
  struct fdt_node stdout_node;
  bool found;
  struct fdt_device device;
};

static void match_console_device(const struct fdt_device* device,
                                 const char* problem, void* context) {
  struct console_match* match = context;
  if (problem != NULL || match->found) {
    return;
  }
  if (match->has_stdout && device->node.offset != match->stdout_node.offset) {
    return;
  }
  match->device = *device;
  match->found = true;
}

bool devices_start_dtb(const struct service_spec* spec,
                       struct service_manager* manager, uint32_t wake,
                       uint64_t wake_bit) {
  struct cpio_file driver;
  if (!devices_find_program(spec->program, &driver)) {
    return false;
  }
  if (service_string_list_contains(&spec->provides, "clock")) {
    struct fdt_device device;
    if (fdt_find_device(device_tree, spec->device_match, &device) != 0) {
      return false;
    }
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
    struct console_match match = {0};
    match.has_stdout = find_stdout_node(device_tree, &match.stdout_node);
    fdt_for_each_device(device_tree, spec->device_match, match_console_device,
                        &match);
    if (!match.found) {
      return false;
    }
    uint32_t control = CAP_SLOT_NULL;
    int err = serial_start_device(&match.device, &driver, &control);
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

static const struct service_spec* find_pci_service(
    const struct service_manager* manager, uint32_t pci_id) {
  for (size_t i = 0; i < manager->service_count; ++i) {
    const struct service_spec* s = &manager->services[i].spec;
    if (!s->disabled && s->device_kind == SERVICE_DEVICE_PCI &&
        s->device_match != NULL && pci_match_id(s->device_match, pci_id)) {
      return s;
    }
  }
  return NULL;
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
  struct pci_device_request request;
  uint32_t caps[CHANNEL_MAX_MESSAGE_CAPS];
  size_t cap_count;
  while (pci_next_request(devices, &request, caps, &cap_count)) {
    const struct service_spec* driver_spec =
        find_pci_service(manager, request.pci_id);
    if (driver_spec == NULL) {
      for (size_t i = 0; i < cap_count; ++i) {
        sys_cap_delete(caps[i]);
      }
      pci_reply(devices, request.id, SYS_ERR_NOT_FOUND);
      continue;
    }
    struct cpio_file binary;
    if (!devices_find_program(driver_spec->program, &binary)) {
      for (size_t i = 0; i < cap_count; ++i) {
        sys_cap_delete(caps[i]);
      }
      pci_reply(devices, request.id, SYS_ERR_NOT_FOUND);
      continue;
    }
    uint32_t channel = CAP_SLOT_NULL;
    err = pci_start_driver(&request, caps, cap_count, &binary,
                           driver_spec->memory_reserved,
                           driver_spec->memory_limit, &channel);
    pci_reply(devices, request.id, err);
    if (err != SYS_OK) {
      if (err == SYS_ERR_UNSUPPORTED) {
        log_line("initd: %04x is not used, as no IOMMU isolates it",
                 request.requester_id);
      } else {
        log_line("initd: cannot start %s for %04x (error -%u)",
                 driver_spec->program, request.requester_id, (unsigned)-err);
      }
      continue;
    }
    if (service_string_list_contains(&driver_spec->provides, "block")) {
      use_disk(manager, channel);
    } else if (service_string_list_contains(&driver_spec->provides, "rng")) {
      log_line("initd: found rng device (%04x)", request.requester_id);
      if (service_manager_find_resource(manager, "rng") == NULL) {
        if (!service_manager_add_resource(manager, "rng", channel,
                                          SERVICE_RESOURCE_NONE, false, NULL)) {
          sys_cap_delete(channel);
        }
      } else {
        sys_cap_delete(channel);
      }
    } else if (service_string_list_contains(&driver_spec->provides,
                                            "console")) {
      log_line("initd: found console device (%04x)", request.requester_id);
      add_watched_resource(manager, "console", channel,
                           SERVICE_RESOURCE_CONNECTOR, wake, wake_bit);
    } else {
      sys_cap_delete(channel);
    }
  }
  return true;
}
