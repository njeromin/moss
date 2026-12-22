#include <pci/host_bridge.h>

#include <common/endian.h>
#include <core/console.h>
#include <firmware/device_tree.h>

#define _CONSOLE_LOG_SUBJECT "pci"

static void visit(const void* dtb, const struct fdt_node* node,
                  phys_addr_t regs, size_t regs_size, void* context) {
  struct memory_range** config = context;
  const void* buses;
  size_t size;
  const char* problem = NULL;
  if (*config != NULL) {
    problem = "only one is supported";
  } else if (fdt_get_property(dtb, node, "bus-range", &buses, &size) == 0 &&
             (size != 2 * sizeof(uint32_t) || be32toh(buses) != 0)) {
    problem = "its buses do not start at zero";
  } else {
    *config = memory_range_create_device(regs, regs_size);
    if (*config == NULL) {
      problem = "invalid configuration space";
    }
  }
  if (problem != NULL) {
    console_log(_CONSOLE_LOG_SUBJECT, "Ignoring host bridge at 0x%zx: %s.\n",
                (size_t)regs, problem);
  }
}

struct memory_range*
pci_find_config_space(const struct device_discovery_info* discovery) {
  struct memory_range* config = NULL;
  device_tree_for_each(discovery, "pci-host-ecam-generic", visit, &config);
  return config;
}
