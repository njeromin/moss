#include <irq/driver.h>

#include <stddef.h>
#include <asm/mmio.h>
#include <common/endian.h>
#include <common/fdt.h>
#include <core/console.h>
#include <memory/vmm.h>

// RISC-V Platform-Level Interrupt Controller:
// https://github.com/riscv/riscv-plic-spec

#define _CONSOLE_LOG_SUBJECT "plic"

#define MAX_LINES 1023
#define MAX_CONTEXTS 15872
#define PRIORITY(line) ((size_t)(line) * 4)
#define ENABLE(context, word) (0x2000 + (context) * 0x80 + (size_t)(word) * 4)
#define THRESHOLD(context) (0x200000 + (context) * 0x1000)
#define CLAIM(context) (THRESHOLD(context) + 4)

#define SUPERVISOR_EXTERNAL 9

static uintptr_t regs;
static uintptr_t claim_register;  // Of the boot CPU's supervisor context.

// Order accesses to device registers and memory around those to the PLIC.
static void order_accesses(void) {
  __asm__ volatile("fence iorw, iorw" ::: "memory");
}

// The PLIC never delivers a line of priority zero. Lines stay enabled instead of
// using the enable bits, as completing a disabled line has no effect.
static void plic_mask(uint32_t line) {
  mmio_write32(regs + PRIORITY(line), 0);
  order_accesses();
}

static void plic_unmask(uint32_t line) {
  order_accesses();
  mmio_write32(regs + PRIORITY(line), 1);
}

static uint32_t plic_claim(void) {
  uint32_t line = mmio_read32(claim_register);
  order_accesses();
  return line;
}

static void plic_complete(uint32_t line) {
  order_accesses();
  mmio_write32(claim_register, line);
}

static const struct irq_controller_ops plic_ops = {
    .mask = plic_mask,
    .unmask = plic_unmask,
    .claim = plic_claim,
    .complete = plic_complete,
};

// Find the phandle of a CPU's own interrupt controller.
static bool cpu_controller(const void* dtb, cpu_hardware_id_t cpu_id,
                           uint32_t* out_phandle) {
  struct fdt_node node;
  struct fdt_node cpu;
  if (fdt_root(dtb, &node) != 0 || fdt_first_child(dtb, &node, &node) != 0) {
    return false;
  }
  while (!fdt_node_name_is(dtb, &node, "cpus")) {
    if (fdt_next_sibling(dtb, &node, &node) != 0) {
      return false;
    }
  }
  if (fdt_first_child(dtb, &node, &cpu) != 0) {
    return false;
  }
  do {
    uint32_t id32;
    uint64_t id = 0;
    if (fdt_property_u32(dtb, &cpu, "reg", &id32) == 0) {
      id = id32;
    } else if (fdt_property_u64(dtb, &cpu, "reg", &id) != 0) {
      continue;
    }
    struct fdt_node child;
    if (id != cpu_id || fdt_first_child(dtb, &cpu, &child) != 0) {
      continue;
    }
    do {
      if (fdt_is_compatible(dtb, &child, "riscv,cpu-intc")) {
        return fdt_property_u32(dtb, &child, "phandle", out_phandle) == 0;
      }
    } while (fdt_next_sibling(dtb, &child, &child) == 0);
  } while (fdt_next_sibling(dtb, &cpu, &cpu) == 0);
  return false;
}

// Contexts are numbered by their position in interrupts-extended, which lists
// <CPU interrupt controller, cause> pairs.
static bool find_context(const struct device_tree_device* device,
                         cpu_hardware_id_t cpu, size_t* out) {
  const size_t entry_size = 2 * sizeof(uint32_t);
  uint32_t phandle;
  const void* data;
  size_t size;
  if (!cpu_controller(device->dtb, cpu, &phandle) ||
      fdt_get_property(device->dtb, &device->node, "interrupts-extended", &data,
                       &size) != 0) {
    return false;
  }
  for (size_t i = 0; i < size / entry_size && i < MAX_CONTEXTS; ++i) {
    const uint8_t* entry = (const uint8_t*)data + i * entry_size;
    if (be32toh(entry) == phandle &&
        be32toh(entry + sizeof(uint32_t)) == SUPERVISOR_EXTERNAL) {
      *out = i;
      return true;
    }
  }
  return false;
}

// Returns NULL on success or the reason for failure.
static const char* start(const struct device_tree_device* device,
                         cpu_hardware_id_t boot_cpu) {
  uint32_t line_count;
  if (fdt_property_u32(device->dtb, &device->node, "riscv,ndev", &line_count) !=
          0 ||
      line_count == 0 || line_count > MAX_LINES) {
    return "invalid number of lines";
  }
  size_t context;
  if (!find_context(device, boot_cpu, &context)) {
    return "it is not connected to the boot CPU";
  }
  if (device->regs_size < CLAIM(context) + sizeof(uint32_t)) {
    return "its registers are too small";
  }
  regs = (uintptr_t)vmm_map_device(device->regs, device->regs_size);
  if (regs == 0) {
    return "cannot map its registers";
  }
  claim_register = regs + CLAIM(context);

  for (uint32_t line = 1; line <= line_count; ++line) {
    mmio_write32(regs + PRIORITY(line), 0);
  }
  for (uint32_t word = 0; word <= line_count / 32; ++word) {
    mmio_write32(regs + ENABLE(context, word), UINT32_MAX);
  }
  mmio_write32(regs + THRESHOLD(context), 0);
  order_accesses();

  const struct irq_controller controller = {.ops = &plic_ops,
                                            .line_count = line_count};
  if (!irq_controller_register(&controller)) {
    return "out of memory";
  }
  __asm__ volatile("csrs sie, %0" : : "r"(1ULL << SUPERVISOR_EXTERNAL));
  console_log(_CONSOLE_LOG_SUBJECT,
              "Started with %zu lines, using context %zu.\n",
              (size_t)line_count, context);
  return NULL;
}

static void probe(const struct device_tree_device* device,
                  cpu_hardware_id_t boot_cpu) {
  const char* problem = start(device, boot_cpu);
  if (problem != NULL) {
    console_log(_CONSOLE_LOG_SUBJECT, "Ignoring PLIC at 0x%zx: %s.\n",
                (size_t)device->regs, problem);
  }
}

const struct irq_fdt_driver plic_fdt_driver = {
    .compatible = "sifive,plic-1.0.0",
    .probe = probe,
};

const struct irq_fdt_driver plic_legacy_fdt_driver = {
    .compatible = "riscv,plic0",
    .probe = probe,
};
