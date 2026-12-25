/* Host test of the service manager dependency and supervision core. Run from
 the repository root:
 cc -std=gnu11 -g -O1 -Wall -Wextra -Werror \
 -fsanitize=undefined -fsanitize-undefined-trap-on-error \
 -Icommon/include -Iuserspace/libs/libservices/include \
 tests/services/manager_test.c userspace/libs/libservices/src/config.c \
 userspace/libs/libservices/src/manager.c \
 -o /tmp/services_manager_test && /tmp/services_manager_test
 */
#undef NDEBUG
#include <assert.h>
#include <services/config.h>
#include <services/manager.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static enum service_add_result add_service(struct service_manager* mgr,
                                           const char* name,
                                           const char* content,
                                           bool allow_override) {
  char* copy = strdup(content);
  struct service_spec spec;
  assert(service_spec_parse(name, copy, &spec, NULL, NULL));
  free(copy);
  enum service_add_result res = service_manager_add(mgr, &spec, allow_override);
  if (res != SERVICE_ADD_OK) {
    service_spec_free(&spec);
  }
  return res;
}

static void add_default_boot_services(struct service_manager* mgr) {
  // Add in reverse order to verify dependency resolution, not insertion order.
  assert(add_service(mgr, "shell",
                     "program shell\n"
                     "for console\n"
                     "after mounts console\n"
                     "uses console clock rng mounts\n"
                     "memory 4M\n"
                     "restart always\n",
                     false) == SERVICE_ADD_OK);
  assert(add_service(mgr, "serial",
                     "program ns16550d\n"
                     "device dtb:ns16550a\n"
                     "after mounts\n"
                     "provides console\n",
                     false) == SERVICE_ADD_OK);
  assert(add_service(mgr, "mounts",
                     "internal mounts\n"
                     "after pci\n"
                     "provides mounts\n",
                     false) == SERVICE_ADD_OK);
  assert(add_service(mgr, "pci",
                     "program pcid\n"
                     "device pci\n"
                     "after clock\n"
                     "provides block rng console\n",
                     false) == SERVICE_ADD_OK);
  assert(add_service(mgr, "clock",
                     "program goldfishrtcd\n"
                     "device dtb:google,goldfish-rtc\n"
                     "provides clock\n",
                     false) == SERVICE_ADD_OK);
}

static void test_boot_order_and_multi_console(void) {
  struct service_manager mgr;
  service_manager_init(&mgr, 1000);
  add_default_boot_services(&mgr);

  size_t idx = 0;
  uint32_t res_id = SERVICE_NO_RESOURCE;

  // 1. clock must run first.
  assert(service_manager_next_ready(&mgr, &idx, &res_id));
  assert(strcmp(mgr.services[idx].spec.name, "clock") == 0);
  assert(res_id == SERVICE_NO_RESOURCE);
  assert(service_manager_add_resource(&mgr, "clock", 10,
                                      SERVICE_RESOURCE_COPY_RO, false, NULL));
  service_manager_mark_active(&mgr, idx);

  // 2. pci runs after clock, registers virtio-console + rng.
  assert(service_manager_next_ready(&mgr, &idx, &res_id));
  assert(strcmp(mgr.services[idx].spec.name, "pci") == 0);
  uint32_t virtio_con = 0;
  assert(service_manager_add_resource(&mgr, "rng", 11, SERVICE_RESOURCE_NONE,
                                      false, NULL));
  assert(service_manager_add_resource(
      &mgr, "console", 12, SERVICE_RESOURCE_CONNECTOR, true, &virtio_con));
  service_manager_mark_active(&mgr, idx);

  // 3. mounts runs after pci; shell must NOT run yet even though virtio_con exists.
  assert(service_manager_next_ready(&mgr, &idx, &res_id));
  assert(strcmp(mgr.services[idx].spec.name, "mounts") == 0);
  assert(service_manager_add_resource(&mgr, "mounts", CAP_SLOT_NULL,
                                      SERVICE_RESOURCE_NONE, false, NULL));
  service_manager_mark_active(&mgr, idx);

  // 4. serial runs after mounts; shell still waits because serial provides console.
  assert(service_manager_next_ready(&mgr, &idx, &res_id));
  assert(strcmp(mgr.services[idx].spec.name, "serial") == 0);
  uint32_t uart_con = 0;
  assert(service_manager_add_resource(
      &mgr, "console", 13, SERVICE_RESOURCE_CONNECTOR, true, &uart_con));
  assert(service_manager_get_resource(&mgr, uart_con)->mode ==
         SERVICE_RESOURCE_CONNECTOR);
  service_manager_mark_active(&mgr, idx);

  // 5. Now shell starts once for each console (virtio_con and uart_con).
  uint32_t shell1 = 0;
  uint32_t shell2 = 0;
  assert(service_manager_next_ready(&mgr, &idx, &res_id));
  assert(strcmp(mgr.services[idx].spec.name, "shell") == 0);
  assert(res_id == virtio_con);
  assert(service_manager_instance_start(&mgr, idx, res_id, 20, &shell1));

  assert(service_manager_next_ready(&mgr, &idx, &res_id));
  assert(strcmp(mgr.services[idx].spec.name, "shell") == 0);
  assert(res_id == uart_con);
  assert(service_manager_instance_start(&mgr, idx, res_id, 21, &shell2));

  // Nothing else ready now.
  assert(!service_manager_next_ready(&mgr, &idx, &res_id));
  assert(service_manager_has_active(&mgr));

  // Shell 1 exits at t=500 -> scheduled to restart at t=1500.
  assert(service_manager_instance_exit(&mgr, shell1, 500));
  uint32_t due = 0;
  uint64_t timeout = 0;
  assert(!service_manager_next_restart(&mgr, 1000, &due, &timeout));
  assert(timeout == 500);
  assert(service_manager_next_restart(&mgr, 1500, &due, &timeout));
  assert(due == shell1 && timeout == 0);
  assert(service_manager_instance_restarted(&mgr, shell1, 22));

  // If virtio_con driver stops while shell1 is waiting to restart, restart is canceled.
  assert(service_manager_instance_exit(&mgr, shell1, 2000));
  service_manager_close_resource(&mgr, virtio_con);
  assert(!service_manager_next_restart(&mgr, 5000, &due, &timeout));
  assert(timeout == TIMEOUT_FOREVER);

  // If uart_con driver stops while shell2 is running, exit does NOT schedule restart.
  service_manager_close_resource(&mgr, uart_con);
  assert(!service_manager_instance_exit(&mgr, shell2, 6000));
  assert(!service_manager_has_active(&mgr));

  service_manager_destroy(&mgr);
}

static void test_overrides_and_needs(void) {
  struct service_manager mgr;
  service_manager_init(&mgr, 1000);
  add_default_boot_services(&mgr);

  // Duplicate in same directory is rejected.
  assert(add_service(&mgr, "shell", "disabled\n", false) ==
         SERVICE_ADD_DUPLICATE);

  // Start clock -> pci -> mounts.
  size_t idx = 0;
  uint32_t res_id = 0;
  assert(service_manager_next_ready(&mgr, &idx, &res_id));
  service_manager_mark_active(&mgr, idx);  // clock
  assert(service_manager_next_ready(&mgr, &idx, &res_id));
  service_manager_mark_active(&mgr, idx);  // pci
  assert(service_manager_next_ready(&mgr, &idx, &res_id));
  assert(strcmp(mgr.services[idx].spec.name, "mounts") == 0);

  // Simulate /etc/services/ overrides loaded during mounts:
  // 1. Overriding already-started clock fails cleanly.
  assert(add_service(&mgr, "clock", "disabled\n", true) ==
         SERVICE_ADD_ALREADY_STARTED);
  // 2. Disabling pending shell succeeds.
  assert(add_service(&mgr, "shell", "disabled\n", true) == SERVICE_ADD_OK);
  // 3. Adding a disk daemon that "needs display" stays blocked until display exists.
  assert(add_service(&mgr, "wmd",
                     "program /bin/wmd\n"
                     "after mounts\n"
                     "needs display\n"
                     "uses display mounts\n",
                     true) == SERVICE_ADD_OK);
  service_manager_mark_active(&mgr, idx);  // mounts

  // serial runs and registers a console, but shell is disabled and wmd needs display.
  assert(service_manager_next_ready(&mgr, &idx, &res_id));
  assert(strcmp(mgr.services[idx].spec.name, "serial") == 0);
  assert(service_manager_add_resource(&mgr, "console", 30,
                                      SERVICE_RESOURCE_CONNECTOR, true, NULL));
  service_manager_mark_active(&mgr, idx);
  assert(!service_manager_next_ready(&mgr, &idx, &res_id));

  // Once display appears dynamically, wmd becomes ready immediately.
  assert(service_manager_add_resource(&mgr, "display", 31,
                                      SERVICE_RESOURCE_CONNECTOR, true, NULL));
  assert(service_manager_next_ready(&mgr, &idx, &res_id));
  assert(strcmp(mgr.services[idx].spec.name, "wmd") == 0);
  assert(service_manager_instance_start(&mgr, idx, res_id, 40, NULL));
  assert(!service_manager_next_ready(&mgr, &idx, &res_id));

  service_manager_destroy(&mgr);
}

static void test_cycles_and_dynamic_scale(void) {
  struct service_manager mgr;
  service_manager_init(&mgr, 100);
  assert(add_service(&mgr, "a", "program a\nafter b\n", false) ==
         SERVICE_ADD_OK);
  assert(add_service(&mgr, "b", "program b\nafter a\n", false) ==
         SERVICE_ADD_OK);
  assert(add_service(&mgr, "c", "program c\n", false) == SERVICE_ADD_OK);

  size_t idx = 0;
  uint32_t res_id = 0;
  assert(service_manager_next_ready(&mgr, &idx, &res_id));
  assert(strcmp(mgr.services[idx].spec.name, "c") == 0);
  service_manager_mark_active(&mgr, idx);
  assert(!service_manager_next_ready(&mgr, &idx, &res_id));

  size_t cyclic = 0;
  assert(service_manager_find_cycle(&mgr, &cyclic));
  service_manager_mark_failed(&mgr, cyclic);
  assert(!service_manager_find_cycle(&mgr, &cyclic));
  // Breaking the cycle allows the other service to proceed.
  assert(service_manager_next_ready(&mgr, &idx, &res_id));
  service_manager_mark_active(&mgr, idx);
  service_manager_destroy(&mgr);

  // Verify dynamic growth well past initial capacities (32 services/resources/instances).
  service_manager_init(&mgr, 100);
  for (int i = 0; i < 32; ++i) {
    char name[32];
    char body[64];
    snprintf(name, sizeof(name), "svc%d", i);
    snprintf(body, sizeof(body), "program /bin/%s\n", name);
    assert(add_service(&mgr, name, body, false) == SERVICE_ADD_OK);
    assert(service_manager_add_resource(&mgr, "gpu", (uint32_t)(100 + i),
                                        SERVICE_RESOURCE_CONNECTOR, false,
                                        NULL));
  }
  size_t started = 0;
  while (service_manager_next_ready(&mgr, &idx, &res_id)) {
    assert(service_manager_instance_start(&mgr, idx, res_id,
                                          (uint32_t)(200 + started), NULL));
    ++started;
  }
  assert(started == 32);
  assert(mgr.service_count == 32);
  assert(mgr.resource_count == 32);
  assert(mgr.instance_count == 32);
  service_manager_destroy(&mgr);
}

static void test_large_dag_and_edge_cases(void) {
  // 1. 500-service dependency chain added in reverse order.
  struct service_manager mgr;
  service_manager_init(&mgr, 100);
  for (int i = 499; i >= 0; --i) {
    char name[32];
    char body[96];
    snprintf(name, sizeof(name), "chain%d", i);
    if (i == 0) {
      snprintf(body, sizeof(body), "program /bin/%s\n", name);
    } else {
      snprintf(body, sizeof(body), "program /bin/%s\nafter chain%d\n", name,
               i - 1);
    }
    assert(add_service(&mgr, name, body, false) == SERVICE_ADD_OK);
  }
  size_t idx = 0;
  uint32_t res_id = SERVICE_NO_RESOURCE;
  for (int expected = 0; expected < 500; ++expected) {
    char name[32];
    snprintf(name, sizeof(name), "chain%d", expected);
    assert(service_manager_next_ready(&mgr, &idx, &res_id));
    assert(strcmp(mgr.services[idx].spec.name, name) == 0);
    service_manager_mark_active(&mgr, idx);
  }
  assert(!service_manager_next_ready(&mgr, &idx, &res_id));
  service_manager_destroy(&mgr);

  // 2. Duplicate edges (after both provider name and provided resource) and
  // self-cycle detection.
  service_manager_init(&mgr, 100);
  assert(add_service(&mgr, "bus", "program bus\nprovides console\n", false) ==
         SERVICE_ADD_OK);
  assert(add_service(&mgr, "app",
                     "program app\nafter bus console\n", false) ==
         SERVICE_ADD_OK);
  assert(add_service(&mgr, "self", "program self\nafter self\n", false) ==
         SERVICE_ADD_OK);

  assert(service_manager_next_ready(&mgr, &idx, &res_id));
  assert(strcmp(mgr.services[idx].spec.name, "bus") == 0);
  service_manager_mark_active(&mgr, idx);

  assert(service_manager_next_ready(&mgr, &idx, &res_id));
  assert(strcmp(mgr.services[idx].spec.name, "app") == 0);
  service_manager_mark_active(&mgr, idx);

  assert(!service_manager_next_ready(&mgr, &idx, &res_id));
  size_t cyclic = 0;
  assert(service_manager_find_cycle(&mgr, &cyclic));
  assert(strcmp(mgr.services[cyclic].spec.name, "self") == 0);
  service_manager_mark_failed(&mgr, cyclic);
  assert(!service_manager_find_cycle(&mgr, &cyclic));
  service_manager_destroy(&mgr);

  // 3. Template with "for console" + "needs display": console arrives before
  // display, and must still launch once display appears.
  service_manager_init(&mgr, 100);
  assert(add_service(&mgr, "termd",
                     "program termd\nfor console\nneeds display\n", false) ==
         SERVICE_ADD_OK);
  uint32_t con = 0;
  assert(service_manager_add_resource(&mgr, "console", 50,
                                      SERVICE_RESOURCE_CONNECTOR, true, &con));
  assert(!service_manager_next_ready(&mgr, &idx, &res_id));
  assert(service_manager_add_resource(&mgr, "display", 51,
                                      SERVICE_RESOURCE_CONNECTOR, true, NULL));
  assert(service_manager_next_ready(&mgr, &idx, &res_id));
  assert(strcmp(mgr.services[idx].spec.name, "termd") == 0 && res_id == con);
  assert(service_manager_instance_start(&mgr, idx, res_id, 60, NULL));
  assert(!service_manager_next_ready(&mgr, &idx, &res_id));
  service_manager_destroy(&mgr);
}

int main(void) {
  test_boot_order_and_multi_console();
  test_overrides_and_needs();
  test_cycles_and_dynamic_scale();
  test_large_dag_and_edge_cases();
  puts("Service manager tests passed.");
  return 0;
}
