#include <services/manager.h>

#include <stdlib.h>
#include <string.h>

#define NO_NODE SIZE_MAX

static char* copy_string(const char* text) {
  size_t len = strlen(text) + 1;
  char* copy = malloc(len);
  if (copy != NULL) {
    memcpy(copy, text, len);
  }
  return copy;
}

static uint64_t hash_string(const char* s) {
  uint64_t hash = 14695981039346656037ULL;
  for (; *s != '\0'; ++s) {
    hash ^= (uint8_t)*s;
    hash *= 1099511628211ULL;
  }
  return hash;
}

static bool push_index(size_t** items, size_t* count, size_t* capacity,
                       size_t value) {
  if (*count == *capacity) {
    size_t next_cap = *capacity == 0 ? 8 : *capacity * 2;
    if (next_cap < *capacity || next_cap > SIZE_MAX / sizeof(size_t)) {
      return false;
    }
    size_t* grown = realloc(*items, next_cap * sizeof(size_t));
    if (grown == NULL) {
      return false;
    }
    *items = grown;
    *capacity = next_cap;
  }
  (*items)[(*count)++] = value;
  return true;
}

static bool enqueue_ready(struct service_manager* mgr, size_t service_index) {
  struct service_entry* entry = &mgr->services[service_index];
  if (entry->in_ready_queue || entry->state != SERVICE_STATE_PENDING) {
    return true;
  }
  if (mgr->ready_tail == mgr->ready_capacity) {
    // Compact consumed prefix before growing.
    if (mgr->ready_head > 0) {
      size_t remaining = mgr->ready_tail - mgr->ready_head;
      if (remaining > 0) {
        memmove(mgr->ready_queue, mgr->ready_queue + mgr->ready_head,
                remaining * sizeof(size_t));
      }
      mgr->ready_head = 0;
      mgr->ready_tail = remaining;
    }
    if (mgr->ready_tail == mgr->ready_capacity) {
      size_t next_cap = mgr->ready_capacity == 0 ? 8 : mgr->ready_capacity * 2;
      if (next_cap < mgr->ready_capacity ||
          next_cap > SIZE_MAX / sizeof(size_t)) {
        return false;
      }
      size_t* grown = realloc(mgr->ready_queue, next_cap * sizeof(size_t));
      if (grown == NULL) {
        return false;
      }
      mgr->ready_queue = grown;
      mgr->ready_capacity = next_cap;
    }
  }
  mgr->ready_queue[mgr->ready_tail++] = service_index;
  entry->in_ready_queue = true;
  return true;
}

static bool needs_satisfied(struct service_manager* mgr,
                            const struct service_spec* spec) {
  for (size_t k = 0; k < spec->needs.count; ++k) {
    if (service_manager_find_resource(mgr, spec->needs.items[k]) == NULL) {
      return false;
    }
  }
  return true;
}

// Temporary open-addressed multi-map mapping service/resource names to the
// PENDING services matching them. Used by rebuild_graph for O(V + E) edge
// construction.
struct name_node {
  size_t service_index;
  bool is_provider;
  size_t next;
};

struct name_bucket {
  const char* key;
  size_t head;
};

struct name_map {
  struct name_bucket* buckets;
  size_t mask;
  struct name_node* nodes;
  size_t node_count;
};

static bool name_map_insert(struct name_map* map, const char* key,
                            size_t service_index, bool is_provider) {
  size_t slot = (size_t)hash_string(key) & map->mask;
  while (map->buckets[slot].key != NULL &&
         strcmp(map->buckets[slot].key, key) != 0) {
    slot = (slot + 1) & map->mask;
  }
  size_t node_idx = map->node_count++;
  map->nodes[node_idx] = (struct name_node){
      .service_index = service_index,
      .is_provider = is_provider,
      .next = map->buckets[slot].key != NULL ? map->buckets[slot].head : NO_NODE,
  };
  map->buckets[slot].key = key;
  map->buckets[slot].head = node_idx;
  return true;
}

static size_t name_map_find(const struct name_map* map, const char* key) {
  size_t slot = (size_t)hash_string(key) & map->mask;
  while (map->buckets[slot].key != NULL) {
    if (strcmp(map->buckets[slot].key, key) == 0) {
      return map->buckets[slot].head;
    }
    slot = (slot + 1) & map->mask;
  }
  return NO_NODE;
}

static bool rebuild_graph(struct service_manager* mgr) {
  mgr->ready_head = 0;
  mgr->ready_tail = 0;
  mgr->waiting_needs_count = 0;
  mgr->active_template_count = 0;

  size_t total_entries = 0;
  for (size_t i = 0; i < mgr->service_count; ++i) {
    struct service_entry* entry = &mgr->services[i];
    entry->unmet_after = 0;
    entry->dependent_count = 0;
    entry->in_ready_queue = false;
    entry->in_waiting_needs = false;
    if (entry->state == SERVICE_STATE_PENDING) {
      total_entries += 1 + entry->spec.provides.count;
    } else if (entry->state == SERVICE_STATE_ACTIVE &&
               entry->spec.for_resource != NULL) {
      if (!push_index(&mgr->active_templates, &mgr->active_template_count,
                      &mgr->active_template_capacity, i)) {
        return false;
      }
    }
  }

  if (total_entries == 0) {
    mgr->graph_dirty = false;
    return true;
  }

  size_t bucket_cap = 16;
  while (bucket_cap < total_entries * 2) {
    if (bucket_cap > SIZE_MAX / 2) {
      return false;
    }
    bucket_cap *= 2;
  }

  struct name_map map = {
      .buckets = calloc(bucket_cap, sizeof(struct name_bucket)),
      .mask = bucket_cap - 1,
      .nodes = malloc(total_entries * sizeof(struct name_node)),
      .node_count = 0,
  };
  size_t* seen_stamp = calloc(mgr->service_count, sizeof(size_t));
  if (map.buckets == NULL || map.nodes == NULL || seen_stamp == NULL) {
    free(map.buckets);
    free(map.nodes);
    free(seen_stamp);
    return false;
  }

  for (size_t j = 0; j < mgr->service_count; ++j) {
    const struct service_entry* entry = &mgr->services[j];
    if (entry->state != SERVICE_STATE_PENDING) {
      continue;
    }
    name_map_insert(&map, entry->spec.name, j, false);
    for (size_t p = 0; p < entry->spec.provides.count; ++p) {
      name_map_insert(&map, entry->spec.provides.items[p], j, true);
    }
  }

  bool ok = true;
  for (size_t i = 0; ok && i < mgr->service_count; ++i) {
    struct service_entry* entry = &mgr->services[i];
    if (entry->state != SERVICE_STATE_PENDING) {
      continue;
    }
    size_t stamp = i + 1;
    for (size_t k = 0; ok && k < entry->spec.after.count; ++k) {
      size_t node = name_map_find(&map, entry->spec.after.items[k]);
      while (node != NO_NODE) {
        size_t j = map.nodes[node].service_index;
        bool is_provider = map.nodes[node].is_provider;
        node = map.nodes[node].next;
        if (is_provider && j == i) {
          continue;
        }
        if (seen_stamp[j] == stamp) {
          continue;
        }
        seen_stamp[j] = stamp;
        struct service_entry* blocker = &mgr->services[j];
        if (!push_index(&blocker->dependents, &blocker->dependent_count,
                        &blocker->dependent_capacity, i)) {
          ok = false;
          break;
        }
        ++entry->unmet_after;
      }
    }
  }

  free(map.buckets);
  free(map.nodes);
  free(seen_stamp);
  if (!ok) {
    return false;
  }

  for (size_t i = 0; i < mgr->service_count; ++i) {
    if (mgr->services[i].state == SERVICE_STATE_PENDING &&
        mgr->services[i].unmet_after == 0) {
      if (!enqueue_ready(mgr, i)) {
        return false;
      }
    }
  }

  mgr->graph_dirty = false;
  return true;
}

static void settle_service(struct service_manager* mgr, size_t service_index,
                           enum service_state new_state) {
  if (service_index >= mgr->service_count) {
    return;
  }
  struct service_entry* entry = &mgr->services[service_index];
  enum service_state prev = entry->state;
  entry->state = new_state;
  if (prev != SERVICE_STATE_PENDING || new_state == SERVICE_STATE_PENDING) {
    return;
  }
  if (mgr->graph_dirty) {
    return;
  }
  for (size_t i = 0; i < entry->dependent_count; ++i) {
    size_t dep_idx = entry->dependents[i];
    struct service_entry* dep = &mgr->services[dep_idx];
    if (dep->state == SERVICE_STATE_PENDING && dep->unmet_after > 0) {
      if (--dep->unmet_after == 0) {
        if (!enqueue_ready(mgr, dep_idx)) {
          mgr->graph_dirty = true;
          return;
        }
      }
    }
  }
}

void service_manager_init(struct service_manager* mgr,
                          uint64_t restart_delay_ns) {
  memset(mgr, 0, sizeof(*mgr));
  mgr->next_resource_id = 1;
  mgr->next_instance_id = 1;
  mgr->restart_delay_ns = restart_delay_ns;
}

void service_manager_destroy(struct service_manager* mgr) {
  if (mgr == NULL) {
    return;
  }
  for (size_t i = 0; i < mgr->service_count; ++i) {
    service_spec_free(&mgr->services[i].spec);
    free(mgr->services[i].dependents);
  }
  free(mgr->services);
  for (size_t i = 0; i < mgr->resource_count; ++i) {
    free(mgr->resources[i].kind);
  }
  free(mgr->resources);
  free(mgr->instances);
  free(mgr->ready_queue);
  free(mgr->waiting_needs);
  free(mgr->active_templates);
  memset(mgr, 0, sizeof(*mgr));
}

static bool find_service_index(const struct service_manager* mgr,
                               const char* name, size_t* out) {
  for (size_t i = 0; i < mgr->service_count; ++i) {
    if (strcmp(mgr->services[i].spec.name, name) == 0) {
      *out = i;
      return true;
    }
  }
  return false;
}

enum service_add_result service_manager_add(struct service_manager* mgr,
                                            struct service_spec* spec,
                                            bool allow_override) {
  size_t existing = 0;
  if (find_service_index(mgr, spec->name, &existing)) {
    if (!allow_override) {
      return SERVICE_ADD_DUPLICATE;
    }
    struct service_entry* entry = &mgr->services[existing];
    if (entry->state != SERVICE_STATE_PENDING &&
        entry->state != SERVICE_STATE_DISABLED) {
      return SERVICE_ADD_ALREADY_STARTED;
    }
    service_spec_free(&entry->spec);
    entry->spec = *spec;
    entry->state =
        spec->disabled ? SERVICE_STATE_DISABLED : SERVICE_STATE_PENDING;
    entry->resource_cursor = 0;
    mgr->graph_dirty = true;
    memset(spec, 0, sizeof(*spec));
    return SERVICE_ADD_OK;
  }

  if (mgr->service_count == mgr->service_capacity) {
    size_t next_cap =
        mgr->service_capacity == 0 ? 8 : mgr->service_capacity * 2;
    if (next_cap < mgr->service_capacity ||
        next_cap > SIZE_MAX / sizeof(struct service_entry)) {
      return SERVICE_ADD_NO_MEM;
    }
    struct service_entry* grown =
        realloc(mgr->services, next_cap * sizeof(struct service_entry));
    if (grown == NULL) {
      return SERVICE_ADD_NO_MEM;
    }
    mgr->services = grown;
    mgr->service_capacity = next_cap;
  }
  struct service_entry* entry = &mgr->services[mgr->service_count++];
  memset(entry, 0, sizeof(*entry));
  entry->spec = *spec;
  entry->state =
      spec->disabled ? SERVICE_STATE_DISABLED : SERVICE_STATE_PENDING;
  mgr->graph_dirty = true;
  memset(spec, 0, sizeof(*spec));
  return SERVICE_ADD_OK;
}

bool service_manager_add_resource(struct service_manager* mgr, const char* kind,
                                  uint32_t handle,
                                  enum service_resource_mode mode, bool watched,
                                  uint32_t* out_id) {
  if (kind == NULL || kind[0] == '\0') {
    return false;
  }
  if (mgr->resource_count == mgr->resource_capacity) {
    size_t next_cap =
        mgr->resource_capacity == 0 ? 8 : mgr->resource_capacity * 2;
    if (next_cap < mgr->resource_capacity ||
        next_cap > SIZE_MAX / sizeof(struct service_resource)) {
      return false;
    }
    struct service_resource* grown =
        realloc(mgr->resources, next_cap * sizeof(struct service_resource));
    if (grown == NULL) {
      return false;
    }
    mgr->resources = grown;
    mgr->resource_capacity = next_cap;
  }
  char* kind_copy = copy_string(kind);
  if (kind_copy == NULL) {
    return false;
  }
  uint32_t id = mgr->next_resource_id++;
  mgr->resources[mgr->resource_count++] = (struct service_resource){
      .id = id,
      .kind = kind_copy,
      .handle = handle,
      .mode = mode,
      .alive = true,
      .watched = watched,
      .cleared = false,
  };
  if (out_id != NULL) {
    *out_id = id;
  }

  // Wake any pending singletons whose "needs" are now satisfied.
  if (!mgr->graph_dirty && mgr->waiting_needs_count > 0) {
    size_t write = 0;
    for (size_t i = 0; i < mgr->waiting_needs_count; ++i) {
      size_t idx = mgr->waiting_needs[i];
      struct service_entry* entry = &mgr->services[idx];
      if (entry->state != SERVICE_STATE_PENDING) {
        entry->in_waiting_needs = false;
        continue;
      }
      if (entry->unmet_after == 0 && needs_satisfied(mgr, &entry->spec)) {
        entry->in_waiting_needs = false;
        if (!enqueue_ready(mgr, idx)) {
          mgr->graph_dirty = true;
          break;
        }
      } else {
        mgr->waiting_needs[write++] = idx;
      }
    }
    mgr->waiting_needs_count = write;
  }
  return true;
}

struct service_resource* service_manager_find_resource(
    struct service_manager* mgr, const char* kind) {
  if (kind == NULL) {
    return NULL;
  }
  for (size_t i = 0; i < mgr->resource_count; ++i) {
    if (mgr->resources[i].alive && strcmp(mgr->resources[i].kind, kind) == 0) {
      return &mgr->resources[i];
    }
  }
  return NULL;
}

struct service_resource* service_manager_get_resource(
    struct service_manager* mgr, uint32_t id) {
  if (id == SERVICE_NO_RESOURCE) {
    return NULL;
  }
  for (size_t i = 0; i < mgr->resource_count; ++i) {
    if (mgr->resources[i].id == id) {
      return &mgr->resources[i];
    }
  }
  return NULL;
}

void service_manager_close_resource(struct service_manager* mgr, uint32_t id) {
  struct service_resource* res = service_manager_get_resource(mgr, id);
  if (res == NULL) {
    return;
  }
  res->alive = false;
  res->watched = false;
  res->handle = CAP_SLOT_NULL;
  for (size_t i = 0; i < mgr->instance_count; ++i) {
    struct service_instance* inst = &mgr->instances[i];
    if (inst->resource_id == id &&
        inst->state == SERVICE_INSTANCE_WAITING_RESTART) {
      inst->state = SERVICE_INSTANCE_STOPPED;
      inst->restart_at = 0;
    }
  }
}

bool service_manager_next_ready(struct service_manager* mgr,
                                size_t* out_service,
                                uint32_t* out_resource_id) {
  if (mgr->graph_dirty && !rebuild_graph(mgr)) {
    return false;
  }

  while (mgr->ready_head < mgr->ready_tail) {
    size_t idx = mgr->ready_queue[mgr->ready_head++];
    struct service_entry* entry = &mgr->services[idx];
    entry->in_ready_queue = false;
    if (entry->state != SERVICE_STATE_PENDING) {
      continue;
    }
    if (entry->spec.for_resource != NULL) {
      // Ordering dependencies are satisfied; activate the template and unblock
      // any downstream "after <template>" services.
      settle_service(mgr, idx, SERVICE_STATE_ACTIVE);
      if (!push_index(&mgr->active_templates, &mgr->active_template_count,
                      &mgr->active_template_capacity, idx)) {
        return false;
      }
      continue;
    }
    if (!needs_satisfied(mgr, &entry->spec)) {
      if (!entry->in_waiting_needs) {
        if (!push_index(&mgr->waiting_needs, &mgr->waiting_needs_count,
                        &mgr->waiting_needs_capacity, idx)) {
          return false;
        }
        entry->in_waiting_needs = true;
      }
      continue;
    }
    *out_service = idx;
    *out_resource_id = SERVICE_NO_RESOURCE;
    return true;
  }

  for (size_t t = 0; t < mgr->active_template_count; ++t) {
    size_t idx = mgr->active_templates[t];
    struct service_entry* entry = &mgr->services[idx];
    if (entry->state != SERVICE_STATE_ACTIVE ||
        !needs_satisfied(mgr, &entry->spec)) {
      continue;
    }
    while (entry->resource_cursor < mgr->resource_count) {
      const struct service_resource* res =
          &mgr->resources[entry->resource_cursor++];
      if (res->alive && strcmp(res->kind, entry->spec.for_resource) == 0) {
        *out_service = idx;
        *out_resource_id = res->id;
        return true;
      }
    }
  }
  return false;
}

static bool dfs_cycle(const struct service_manager* mgr, size_t index,
                      uint8_t* color, size_t* out_service) {
  color[index] = 1;
  const struct service_entry* entry = &mgr->services[index];
  for (size_t i = 0; i < entry->dependent_count; ++i) {
    size_t next = entry->dependents[i];
    if (mgr->services[next].state != SERVICE_STATE_PENDING) {
      continue;
    }
    if (color[next] == 1) {
      *out_service = next;
      return true;
    }
    if (color[next] == 0 && dfs_cycle(mgr, next, color, out_service)) {
      return true;
    }
  }
  color[index] = 2;
  return false;
}

bool service_manager_find_cycle(struct service_manager* mgr,
                                size_t* out_service) {
  if (mgr->service_count == 0) {
    return false;
  }
  if (mgr->graph_dirty && !rebuild_graph(mgr)) {
    return false;
  }
  uint8_t* color = calloc(mgr->service_count, sizeof(uint8_t));
  if (color == NULL) {
    return false;
  }
  bool found = false;
  for (size_t i = 0; i < mgr->service_count; ++i) {
    if (mgr->services[i].state == SERVICE_STATE_PENDING && color[i] == 0) {
      if (dfs_cycle(mgr, i, color, out_service)) {
        found = true;
        break;
      }
    }
  }
  free(color);
  return found;
}

void service_manager_mark_active(struct service_manager* mgr,
                                 size_t service_index) {
  settle_service(mgr, service_index, SERVICE_STATE_ACTIVE);
}

void service_manager_mark_failed(struct service_manager* mgr,
                                 size_t service_index) {
  settle_service(mgr, service_index, SERVICE_STATE_FAILED);
}

bool service_manager_instance_start(struct service_manager* mgr,
                                    size_t service_index, uint32_t resource_id,
                                    uint32_t ended_handle, uint32_t* out_id) {
  if (service_index >= mgr->service_count) {
    return false;
  }
  if (mgr->instance_count == mgr->instance_capacity) {
    size_t next_cap =
        mgr->instance_capacity == 0 ? 8 : mgr->instance_capacity * 2;
    if (next_cap < mgr->instance_capacity ||
        next_cap > SIZE_MAX / sizeof(struct service_instance)) {
      return false;
    }
    struct service_instance* grown =
        realloc(mgr->instances, next_cap * sizeof(struct service_instance));
    if (grown == NULL) {
      return false;
    }
    mgr->instances = grown;
    mgr->instance_capacity = next_cap;
  }
  uint32_t id = mgr->next_instance_id++;
  mgr->instances[mgr->instance_count++] = (struct service_instance){
      .id = id,
      .service_index = service_index,
      .resource_id = resource_id,
      .state = SERVICE_INSTANCE_RUNNING,
      .ended_handle = ended_handle,
      .restart_at = 0,
  };
  settle_service(mgr, service_index, SERVICE_STATE_ACTIVE);
  if (out_id != NULL) {
    *out_id = id;
  }
  return true;
}

struct service_instance* service_manager_get_instance(
    struct service_manager* mgr, uint32_t id) {
  if (id == SERVICE_NO_INSTANCE) {
    return NULL;
  }
  for (size_t i = 0; i < mgr->instance_count; ++i) {
    if (mgr->instances[i].id == id) {
      return &mgr->instances[i];
    }
  }
  return NULL;
}

bool service_manager_instance_restarted(struct service_manager* mgr,
                                        uint32_t instance_id,
                                        uint32_t ended_handle) {
  struct service_instance* inst =
      service_manager_get_instance(mgr, instance_id);
  if (inst == NULL) {
    return false;
  }
  inst->state = SERVICE_INSTANCE_RUNNING;
  inst->ended_handle = ended_handle;
  inst->restart_at = 0;
  return true;
}

void service_manager_instance_fail(struct service_manager* mgr,
                                   uint32_t instance_id) {
  struct service_instance* inst =
      service_manager_get_instance(mgr, instance_id);
  if (inst == NULL) {
    return;
  }
  inst->state = SERVICE_INSTANCE_STOPPED;
  inst->ended_handle = CAP_SLOT_NULL;
  inst->restart_at = 0;
}

bool service_manager_instance_exit(struct service_manager* mgr,
                                   uint32_t instance_id, uint64_t now_ns) {
  struct service_instance* inst =
      service_manager_get_instance(mgr, instance_id);
  if (inst == NULL) {
    return false;
  }
  inst->ended_handle = CAP_SLOT_NULL;
  const struct service_entry* entry = &mgr->services[inst->service_index];
  bool resource_ok = true;
  if (inst->resource_id != SERVICE_NO_RESOURCE) {
    const struct service_resource* res =
        service_manager_get_resource(mgr, inst->resource_id);
    resource_ok = res != NULL && res->alive;
  }
  if (entry->spec.restart == SERVICE_RESTART_ALWAYS && resource_ok &&
      entry->state == SERVICE_STATE_ACTIVE) {
    inst->state = SERVICE_INSTANCE_WAITING_RESTART;
    inst->restart_at = now_ns + mgr->restart_delay_ns;
    return true;
  }
  inst->state = SERVICE_INSTANCE_STOPPED;
  inst->restart_at = 0;
  return false;
}

bool service_manager_next_restart(const struct service_manager* mgr,
                                  uint64_t now_ns, uint32_t* out_instance_id,
                                  uint64_t* out_timeout_ns) {
  uint64_t min_wait = TIMEOUT_FOREVER;
  for (size_t i = 0; i < mgr->instance_count; ++i) {
    const struct service_instance* inst = &mgr->instances[i];
    if (inst->state != SERVICE_INSTANCE_WAITING_RESTART) {
      continue;
    }
    if (now_ns >= inst->restart_at) {
      if (out_instance_id != NULL) {
        *out_instance_id = inst->id;
      }
      if (out_timeout_ns != NULL) {
        *out_timeout_ns = 0;
      }
      return true;
    }
    uint64_t wait = inst->restart_at - now_ns;
    if (wait < min_wait) {
      min_wait = wait;
    }
  }
  if (out_instance_id != NULL) {
    *out_instance_id = SERVICE_NO_INSTANCE;
  }
  if (out_timeout_ns != NULL) {
    *out_timeout_ns = min_wait;
  }
  return false;
}

bool service_manager_has_active(const struct service_manager* mgr) {
  for (size_t i = 0; i < mgr->instance_count; ++i) {
    if (mgr->instances[i].state == SERVICE_INSTANCE_RUNNING ||
        mgr->instances[i].state == SERVICE_INSTANCE_WAITING_RESTART) {
      return true;
    }
  }
  return false;
}
