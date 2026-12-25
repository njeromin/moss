#include <log.h>
#include <memory_range.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <syscall.h>
#include <common/cpio.h>
#include <fsd/protocol.h>
#include <program/console.h>
#include <program/program.h>
#include <rng/client.h>
#include <serial/client.h>
#include <services/config.h>
#include <services/manager.h>
#include "devices.h"
#include "loader.h"
#include "mounts.h"

#define RESTART_DELAY_NS 1000000000ULL
#define MAX_PROGRAM_SIZE (16 * 1024 * 1024)

#define WAKE_RESOURCE (1ULL << 0)
#define WAKE_INSTANCE (1ULL << 1)

static uint32_t wake_notification = CAP_SLOT_NULL;
static bool services_doubtful;
static struct service_manager manager;

// Hide the messages from starting the system, unless they say that something is
// wrong with the root or services. Those after a shell has stopped may say why,
// so they stay.
static void clear_screen(struct service_resource* console, uint32_t serial) {
  static const char clear[] = "\x1b[2J\x1b[H";
  if (!console->cleared && !mounts_doubtful() && !services_doubtful) {
    console->cleared = true;
    serial_write(serial, clear, sizeof(clear) - 1);
  }
}

static int load_service_program(const struct service_spec* spec,
                                struct program* out) {
  if (spec->program[0] == '/') {
    void* elf = NULL;
    size_t elf_size = 0;
    int status =
        mounts_read_file(spec->program, MAX_PROGRAM_SIZE, &elf, &elf_size);
    if (status != FSD_SUCCESS) {
      log_line("initd: cannot read %s (error -%u)", spec->program,
               (unsigned)-status);
      return SYS_ERR_NOT_FOUND;
    }
    int err = program_load(elf, elf_size, spec->memory_reserved,
                           spec->memory_limit, out);
    free(elf);
    return err;
  }
  struct cpio_file file;
  if (!devices_find_program(spec->program, &file)) {
    return SYS_ERR_NOT_FOUND;
  }
  return program_load(file.data, file.size, spec->memory_reserved,
                      spec->memory_limit, out);
}

static struct service_resource* pick_resource(const struct service_spec* spec,
                                              uint32_t resource_id,
                                              const char* kind) {
  if (resource_id != SERVICE_NO_RESOURCE && spec->for_resource != NULL &&
      strcmp(spec->for_resource, kind) == 0) {
    return service_manager_get_resource(&manager, resource_id);
  }
  return service_manager_find_resource(&manager, kind);
}

static int acquire_resource(const struct service_resource* res,
                            uint32_t* out_cap) {
  if (res == NULL || !res->alive || res->handle == CAP_SLOT_NULL) {
    return SYS_ERR_NOT_FOUND;
  }
  switch (res->mode) {
    case SERVICE_RESOURCE_CONNECTOR: {
      uint32_t client = CAP_SLOT_NULL;
      uint32_t server = CAP_SLOT_NULL;
      int err =
          sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &client, &server);
      if (err != SYS_OK) {
        return err;
      }
      err = sys_channel_write(res->handle, NULL, 0, &server, 1);
      if (err != SYS_OK) {
        sys_cap_delete(server);
        sys_cap_delete(client);
        return err;
      }
      *out_cap = client;
      return SYS_OK;
    }
    case SERVICE_RESOURCE_COPY:
      return sys_cap_copy(res->handle, CAP_SLOT_CNODE, CAP_SLOT_ANY, 0,
                          out_cap);
    case SERVICE_RESOURCE_COPY_RO:
      return sys_cap_copy(res->handle, CAP_SLOT_CNODE, CAP_SLOT_ANY,
                          CAP_RIGHT_READ, out_cap);
    case SERVICE_RESOURCE_NONE:
      return SYS_ERR_UNSUPPORTED;
  }
  return SYS_ERR_UNSUPPORTED;
}

struct provided_connector {
  const char* kind;
  char* startup_name;
  uint32_t manager_end;
};

static bool append_service(struct program_service** list, size_t* count,
                           size_t* capacity, const char* name,
                           uint32_t channel) {
  if (*count == *capacity) {
    size_t next_cap = *capacity == 0 ? 4 : *capacity * 2;
    struct program_service* grown = realloc(*list, next_cap * sizeof(*grown));
    if (grown == NULL) {
      return false;
    }
    *list = grown;
    *capacity = next_cap;
  }
  (*list)[(*count)++] =
      (struct program_service){.name = name, .channel = channel};
  return true;
}

static int prepare_startup_services(const struct service_spec* spec,
                                    uint32_t resource_id,
                                    struct program_service** out_services,
                                    size_t* out_count,
                                    struct provided_connector** out_provided,
                                    size_t* out_provided_count) {
  struct program_service* list = NULL;
  size_t count = 0;
  size_t capacity = 0;
  struct provided_connector* provided = NULL;
  size_t provided_count = 0;
  int err = SYS_OK;

  // Connect or copy any non-legacy named resources listed in "uses".
  for (size_t i = 0; i < spec->uses.count; ++i) {
    const char* cap_name = spec->uses.items[i];
    if (strcmp(cap_name, "console") == 0 || strcmp(cap_name, "clock") == 0 ||
        strcmp(cap_name, "rng") == 0 || strcmp(cap_name, "mounts") == 0 ||
        strcmp(cap_name, "power") == 0) {
      continue;
    }
    struct service_resource* res = pick_resource(spec, resource_id, cap_name);
    uint32_t cap = CAP_SLOT_NULL;
    if (acquire_resource(res, &cap) != SYS_OK) {
      continue;
    }
    if (!append_service(&list, &count, &capacity, cap_name, cap)) {
      sys_cap_delete(cap);
      err = SYS_ERR_NO_MEM;
      break;
    }
  }

  // Create a connector channel pair for each resource this service provides.
  if (err == SYS_OK && spec->provides.count > 0) {
    provided = calloc(spec->provides.count, sizeof(*provided));
    if (provided == NULL) {
      err = SYS_ERR_NO_MEM;
    }
    const size_t prefix_len = sizeof(PROGRAM_PROVIDE_PREFIX) - 1;
    for (size_t i = 0; err == SYS_OK && i < spec->provides.count; ++i) {
      const char* kind = spec->provides.items[i];
      size_t kind_len = strlen(kind);
      char* startup_name = malloc(prefix_len + kind_len + 1);
      if (startup_name == NULL) {
        err = SYS_ERR_NO_MEM;
        break;
      }
      memcpy(startup_name, PROGRAM_PROVIDE_PREFIX, prefix_len);
      memcpy(startup_name + prefix_len, kind, kind_len + 1);

      uint32_t manager_end = CAP_SLOT_NULL;
      uint32_t service_end = CAP_SLOT_NULL;
      err = sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &manager_end,
                               &service_end);
      if (err != SYS_OK) {
        free(startup_name);
        break;
      }
      if (!append_service(&list, &count, &capacity, startup_name,
                          service_end)) {
        sys_cap_delete(manager_end);
        sys_cap_delete(service_end);
        free(startup_name);
        err = SYS_ERR_NO_MEM;
        break;
      }
      provided[provided_count++] = (struct provided_connector){
          .kind = kind,
          .startup_name = startup_name,
          .manager_end = manager_end,
      };
    }
  }

  if (err != SYS_OK) {
    for (size_t i = 0; i < count; ++i) {
      sys_cap_delete(list[i].channel);
    }
    free(list);
    for (size_t i = 0; i < provided_count; ++i) {
      sys_cap_delete(provided[i].manager_end);
      free(provided[i].startup_name);
    }
    free(provided);
    return err;
  }

  *out_services = list;
  *out_count = count;
  *out_provided = provided;
  *out_provided_count = provided_count;
  return SYS_OK;
}

static int start_program_once(const struct service_spec* spec,
                              uint32_t resource_id, uint32_t* ended) {
  struct program program;
  int err = load_service_program(spec, &program);
  if (err != SYS_OK) {
    return err;
  }

  uint32_t console_slot = CAP_SLOT_NULL;
  uint32_t clock_slot = CAP_SLOT_NULL;
  uint32_t rng_slot = CAP_SLOT_NULL;

  if (service_string_list_contains(&spec->uses, "console")) {
    struct service_resource* console =
        pick_resource(spec, resource_id, "console");
    if (console != NULL && console->alive) {
      err = acquire_resource(console, &console_slot);
      if (err != SYS_OK) {
        program_destroy(&program);
        return err;
      }
      clear_screen(console, console_slot);
    }
  }
  if (service_string_list_contains(&spec->uses, "clock")) {
    struct service_resource* clock =
        service_manager_find_resource(&manager, "clock");
    clock_slot = clock != NULL ? clock->handle : CAP_SLOT_NULL;
  }
  if (service_string_list_contains(&spec->uses, "rng")) {
    struct service_resource* rng =
        service_manager_find_resource(&manager, "rng");
    if (rng != NULL && rng->handle != CAP_SLOT_NULL &&
        rng_clone(rng->handle, &rng_slot) != 0) {
      log_line("initd: cannot clone rng channel");
      rng_slot = CAP_SLOT_NULL;
    }
  }

  struct program_service* extra_services = NULL;
  size_t extra_count = 0;
  struct provided_connector* provided = NULL;
  size_t provided_count = 0;
  err = prepare_startup_services(spec, resource_id, &extra_services,
                                 &extra_count, &provided, &provided_count);
  if (err != SYS_OK) {
    if (console_slot != CAP_SLOT_NULL) {
      sys_cap_delete(console_slot);
    }
    if (rng_slot != CAP_SLOT_NULL) {
      sys_cap_delete(rng_slot);
    }
    program_destroy(&program);
    return err;
  }

  struct program_startup startup = {
      .argument_count = 1,
      .arguments = {spec->program},
      .directory = "/",
      .service_count = extra_count,
      .services = extra_services,
  };
  for (size_t i = 0;
       i < spec->args.count && startup.argument_count < PROGRAM_MAX_ARGUMENTS;
       ++i) {
    startup.arguments[startup.argument_count++] = spec->args.items[i];
  }
  if (service_string_list_contains(&spec->uses, "mounts")) {
    mounts_open(&startup);
  }
  err = program_start_console(&program, console_slot, clock_slot, rng_slot,
                              &startup, ended);
  free(extra_services);
  for (size_t i = 0; i < provided_count; ++i) {
    free(provided[i].startup_name);
    if (err != SYS_OK) {
      sys_cap_delete(provided[i].manager_end);
      continue;
    }
    if (sys_channel_bind(provided[i].manager_end, SIGNAL_PEER_CLOSED,
                         wake_notification, WAKE_RESOURCE) != SYS_OK ||
        !service_manager_add_resource(&manager, provided[i].kind,
                                      provided[i].manager_end,
                                      SERVICE_RESOURCE_CONNECTOR, true, NULL)) {
      log_line("initd: cannot register %s resource", provided[i].kind);
      sys_cap_delete(provided[i].manager_end);
    }
  }
  free(provided);
  return err;
}

static void record_launch_failure(size_t service_index, uint32_t resource_id,
                                  uint32_t restart_instance_id) {
  const struct service_spec* spec = &manager.services[service_index].spec;
  if (restart_instance_id != SERVICE_NO_INSTANCE) {
    service_manager_instance_fail(&manager, restart_instance_id);
  } else if (spec->for_resource != NULL) {
    uint32_t failed_id = SERVICE_NO_INSTANCE;
    if (service_manager_instance_start(&manager, service_index, resource_id,
                                       CAP_SLOT_NULL, &failed_id)) {
      service_manager_instance_fail(&manager, failed_id);
    }
  } else {
    service_manager_mark_failed(&manager, service_index);
  }
}

static void launch_program_service(size_t service_index, uint32_t resource_id,
                                   uint32_t restart_instance_id) {
  const struct service_spec* spec = &manager.services[service_index].spec;
  uint32_t ended = CAP_SLOT_NULL;
  int err = start_program_once(spec, resource_id, &ended);
  if (err != SYS_OK) {
    log_line("initd: cannot start %s (error -%u)", spec->name, (unsigned)-err);
    record_launch_failure(service_index, resource_id, restart_instance_id);
    return;
  }

  err = sys_channel_bind(ended, SIGNAL_READABLE | SIGNAL_PEER_CLOSED,
                         wake_notification, WAKE_INSTANCE);
  if (err != SYS_OK) {
    log_line("initd: cannot watch %s (error -%u)", spec->name, (unsigned)-err);
    sys_cap_delete(ended);
    record_launch_failure(service_index, resource_id, restart_instance_id);
    return;
  }

  if (restart_instance_id != SERVICE_NO_INSTANCE) {
    service_manager_instance_restarted(&manager, restart_instance_id, ended);
  } else if (!service_manager_instance_start(&manager, service_index,
                                             resource_id, ended, NULL)) {
    log_line("initd: cannot track %s", spec->name);
    sys_cap_delete(ended);
  }
}

static void request_reset(uint32_t type) {
  log_line("initd: %s",
           type == SYSTEM_RESET_SHUTDOWN ? "powering off" : "rebooting");
  mounts_sync();
  int err = sys_system_reset(CAP_SLOT_POWER, type);
  log_line("initd: system reset failed (error -%u)", (unsigned)-err);
}

static void check_instance(struct service_instance* inst, uint64_t now) {
  if (inst->state != SERVICE_INSTANCE_RUNNING ||
      inst->ended_handle == CAP_SLOT_NULL) {
    return;
  }
  const struct service_spec* spec = &manager.services[inst->service_index].spec;
  for (;;) {
    uint32_t request = 0;
    size_t size = 0;
    size_t cap_count = 0;
    int err = sys_channel_read(inst->ended_handle, &request, sizeof(request),
                               &size, NULL, 0, &cap_count);
    if (err == SYS_OK) {
      if (size == sizeof(request) &&
          (request == SYSTEM_RESET_SHUTDOWN || request == SYSTEM_RESET_REBOOT ||
           request == SYSTEM_RESET_WARM_REBOOT)) {
        if (service_string_list_contains(&spec->uses, "power")) {
          request_reset(request);
        } else {
          log_line("initd: %s is not allowed to reset the system", spec->name);
        }
      }
      continue;
    }
    if (err == SYS_ERR_WOULD_BLOCK) {
      return;
    }
    if (err == SYS_ERR_PEER_CLOSED ||
        sys_object_wait_one(inst->ended_handle, SIGNAL_PEER_CLOSED, 0, NULL) ==
            SYS_OK) {
      sys_cap_delete(inst->ended_handle);
      log_line("initd: %s has stopped", spec->name);
      service_manager_instance_exit(&manager, inst->id, now);
    }
    return;
  }
}

static void start_ready_services(void) {
  for (;;) {
    size_t service_index = 0;
    uint32_t resource_id = SERVICE_NO_RESOURCE;
    while (service_manager_next_ready(&manager, &service_index, &resource_id)) {
      const struct service_spec* spec = &manager.services[service_index].spec;
      if (spec->internal == SERVICE_INTERNAL_MOUNTS) {
        mounts_arrange(devices_boot_arguments());
        if (mounts_has_root()) {
          service_manager_add_resource(&manager, "mounts", CAP_SLOT_NULL,
                                       SERVICE_RESOURCE_NONE, false, NULL);
          loader_load_disk(&manager, &services_doubtful);
        }
        service_manager_mark_active(&manager, service_index);
      } else if (spec->device_kind == SERVICE_DEVICE_DTB) {
        if (devices_start_dtb(spec, &manager, wake_notification,
                              WAKE_RESOURCE)) {
          service_manager_mark_active(&manager, service_index);
        } else {
          service_manager_mark_failed(&manager, service_index);
        }
      } else if (spec->device_kind == SERVICE_DEVICE_PCI) {
        if (spec->device_match != NULL) {
          // Matched and started by pcid from etc/services/*.service.
          service_manager_mark_active(&manager, service_index);
        } else if (devices_start_pci(spec, &manager, wake_notification,
                                     WAKE_RESOURCE)) {
          service_manager_mark_active(&manager, service_index);
        } else {
          service_manager_mark_failed(&manager, service_index);
        }
      } else {
        launch_program_service(service_index, resource_id, SERVICE_NO_INSTANCE);
      }
    }

    size_t cyclic = 0;
    if (!service_manager_find_cycle(&manager, &cyclic)) {
      break;
    }
    log_line("initd: %s: dependency cycle", manager.services[cyclic].spec.name);
    services_doubtful = true;
    service_manager_mark_failed(&manager, cyclic);
  }
}

static void supervise(void) {
  for (;;) {
    start_ready_services();

    uint64_t now = 0;
    sys_clock_get(&now);
    uint64_t timeout = TIMEOUT_FOREVER;
    uint32_t restart_id = SERVICE_NO_INSTANCE;
    while (service_manager_next_restart(&manager, now, &restart_id, &timeout)) {
      struct service_instance* inst =
          service_manager_get_instance(&manager, restart_id);
      if (inst != NULL) {
        launch_program_service(inst->service_index, inst->resource_id,
                               inst->id);
      }
      sys_clock_get(&now);
    }

    if (!service_manager_has_active(&manager)) {
      break;
    }

    uint64_t bits = 0;
    int err = sys_notification_wait(wake_notification, timeout, &bits);
    if (err != SYS_OK && err != SYS_ERR_TIMED_OUT) {
      break;
    }

    sys_clock_get(&now);
    if (bits & WAKE_RESOURCE) {
      for (size_t i = 0; i < manager.resource_count; ++i) {
        struct service_resource* res = &manager.resources[i];
        if (!res->alive || !res->watched || res->handle == CAP_SLOT_NULL) {
          continue;
        }
        if (sys_object_wait_one(res->handle, SIGNAL_PEER_CLOSED, 0, NULL) ==
            SYS_OK) {
          log_line("initd: %s driver has stopped", res->kind);
          sys_cap_delete(res->handle);
          service_manager_close_resource(&manager, res->id);
        }
      }
    }
    if (bits & WAKE_INSTANCE) {
      for (size_t i = 0; i < manager.instance_count; ++i) {
        check_instance(&manager.instances[i], now);
      }
    }
  }
}

int main(void) {
  const void* dtb;
  size_t dtb_size;
  int err = memory_range_map(CAP_SLOT_DEVICE_TREE, &dtb, &dtb_size);
  if (err != SYS_OK) {
    log_line("initd: cannot map device tree (error -%u)", (unsigned)-err);
    return 1;
  }
  const void* initramfs;
  size_t initramfs_size;
  err = memory_range_map(CAP_SLOT_INITRAMFS, &initramfs, &initramfs_size);
  if (err != SYS_OK) {
    log_line("initd: cannot map initramfs (error -%u)", (unsigned)-err);
    return 1;
  }
  err = sys_notification_create(CAP_SLOT_ANY, &wake_notification);
  if (err != SYS_OK) {
    log_line("initd: cannot create notification (error -%u)", (unsigned)-err);
    return 1;
  }

  devices_init(dtb, initramfs, initramfs_size);
  service_manager_init(&manager, RESTART_DELAY_NS);
  loader_load_initramfs(&manager, initramfs, initramfs_size);
  supervise();
  service_manager_destroy(&manager);
  sys_cap_delete(wake_notification);
  return 0;
}
