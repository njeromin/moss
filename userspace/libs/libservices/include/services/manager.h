#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <services/config.h>

#define SERVICE_NO_RESOURCE 0u
#define SERVICE_NO_INSTANCE 0u

enum service_state {
  SERVICE_STATE_PENDING = 0,
  SERVICE_STATE_ACTIVE,
  SERVICE_STATE_FAILED,
  SERVICE_STATE_DISABLED,
};

enum service_add_result {
  SERVICE_ADD_OK = 0,
  SERVICE_ADD_DUPLICATE,
  SERVICE_ADD_ALREADY_STARTED,
  SERVICE_ADD_NO_MEM,
};

enum service_instance_state {
  SERVICE_INSTANCE_RUNNING = 0,
  SERVICE_INSTANCE_WAITING_RESTART,
  SERVICE_INSTANCE_STOPPED,
};

struct service_entry {
  struct service_spec spec;
  enum service_state state;
  // Kahn's algorithm scheduling state (rebuilt on demand when graph_dirty).
  size_t unmet_after;
  size_t* dependents;
  size_t dependent_count;
  size_t dependent_capacity;
  bool in_ready_queue;
  bool in_waiting_needs;
  size_t resource_cursor;
};

enum service_resource_mode {
  SERVICE_RESOURCE_NONE = 0,
  SERVICE_RESOURCE_COPY,
  SERVICE_RESOURCE_COPY_RO,
  SERVICE_RESOURCE_CONNECTOR,
};

struct service_resource {
  uint32_t id;
  char* kind;
  uint32_t handle;
  enum service_resource_mode mode;
  bool alive;
  bool watched;
  bool cleared;
};

struct service_instance {
  uint32_t id;
  size_t service_index;
  uint32_t resource_id;
  enum service_instance_state state;
  uint32_t ended_handle;
  uint64_t restart_at;
};

struct service_manager {
  struct service_entry* services;
  size_t service_count;
  size_t service_capacity;

  struct service_resource* resources;
  size_t resource_count;
  size_t resource_capacity;
  uint32_t next_resource_id;

  struct service_instance* instances;
  size_t instance_count;
  size_t instance_capacity;
  uint32_t next_instance_id;

  size_t* ready_queue;
  size_t ready_head;
  size_t ready_tail;
  size_t ready_capacity;

  size_t* waiting_needs;
  size_t waiting_needs_count;
  size_t waiting_needs_capacity;

  size_t* active_templates;
  size_t active_template_count;
  size_t active_template_capacity;

  bool graph_dirty;
  uint64_t restart_delay_ns;
};

void service_manager_init(struct service_manager* mgr,
                          uint64_t restart_delay_ns);
void service_manager_destroy(struct service_manager* mgr);

// Add a parsed service specification. On SERVICE_ADD_OK, ownership of *spec
// moves into mgr and *spec is zeroed. If a service with the same name already
// exists, allow_override permits replacing it only while it is still PENDING
// or DISABLED.
enum service_add_result service_manager_add(struct service_manager* mgr,
                                            struct service_spec* spec,
                                            bool allow_override);

// Register a newly discovered resource (e.g. "clock", "rng", "mounts",
// "console"). mode says how clients obtain a capability from handle. Returns
// false only on allocation failure.
bool service_manager_add_resource(struct service_manager* mgr, const char* kind,
                                  uint32_t handle,
                                  enum service_resource_mode mode, bool watched,
                                  uint32_t* out_id);

// Find the first alive resource of kind, or NULL.
struct service_resource* service_manager_find_resource(
    struct service_manager* mgr, const char* kind);

// Find a resource by its id, or NULL.
struct service_resource* service_manager_get_resource(
    struct service_manager* mgr, uint32_t id);

// Mark a resource closed and cancel any pending restarts bound to it.
void service_manager_close_resource(struct service_manager* mgr, uint32_t id);

// Find the next service ready to start (or the next (service, resource) pair
// for a "for <resource>" template service). Returns false when nothing is ready.
bool service_manager_next_ready(struct service_manager* mgr,
                                size_t* out_service, uint32_t* out_resource_id);

// Detect a dependency cycle among PENDING services. If one is found, returns
// true and writes one participating service index to *out_service.
bool service_manager_find_cycle(struct service_manager* mgr,
                                size_t* out_service);

void service_manager_mark_active(struct service_manager* mgr,
                                 size_t service_index);
void service_manager_mark_failed(struct service_manager* mgr,
                                 size_t service_index);

// Record a newly launched running instance of a program service.
bool service_manager_instance_start(struct service_manager* mgr,
                                    size_t service_index, uint32_t resource_id,
                                    uint32_t ended_handle, uint32_t* out_id);

// Find an instance by its id, or NULL.
struct service_instance* service_manager_get_instance(
    struct service_manager* mgr, uint32_t id);

// Update an instance after a scheduled restart succeeds or fails.
bool service_manager_instance_restarted(struct service_manager* mgr,
                                        uint32_t instance_id,
                                        uint32_t ended_handle);
void service_manager_instance_fail(struct service_manager* mgr,
                                   uint32_t instance_id);

// Record that a running instance exited at now_ns. Returns true if a restart
// was scheduled.
bool service_manager_instance_exit(struct service_manager* mgr,
                                   uint32_t instance_id, uint64_t now_ns);

// Find an instance due to restart at now_ns. If one is due, sets
// *out_instance_id and returns true. Otherwise sets *out_timeout_ns to the
// time until the next scheduled restart (or TIMEOUT_FOREVER) and returns false.
bool service_manager_next_restart(const struct service_manager* mgr,
                                  uint64_t now_ns, uint32_t* out_instance_id,
                                  uint64_t* out_timeout_ns);

// Whether any supervised instance is currently running or scheduled to restart.
bool service_manager_has_active(const struct service_manager* mgr);
