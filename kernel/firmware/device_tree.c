#include <firmware/device_tree.h>

#include <arch/memory/layout.h>
#include <core/console.h>

#define _CONSOLE_LOG_SUBJECT "device_tree"

struct search {
  const char* compatible;
  device_tree_visit_fn visit;
  void* context;
};

static void visit_usable(const struct fdt_device* device, const char* problem,
                         void* context) {
  const struct search* search = context;
  if (problem != NULL) {
    console_log(_CONSOLE_LOG_SUBJECT, "Skipping %s node: %s.\n",
                search->compatible, problem);
    return;
  }
  search->visit(device, search->context);
}

void device_tree_for_each(const struct device_discovery_info* discovery,
                          const char* compatible, device_tree_visit_fn visit,
                          void* context) {
  if (discovery == NULL || discovery->dtb_phys == 0) {
    return;
  }
  struct search search = {
      .compatible = compatible, .visit = visit, .context = context};
  fdt_for_each_device((const void*)arch_phys_to_virt(discovery->dtb_phys),
                      compatible, visit_usable, &search);
}
