#include <core/kmain.h>

#include <arch/memory/layout.h>
#include <arch/panic.h>
#include <common/endian.h>
#include <common/fdt.h>
#include <common/memory.h>
#include <core/console.h>
#include <core/panic.h>
#include <memory/budget.h>
#include <memory/init.h>
#include <memory/kernel_stack.h>
#include <memory/memory_range.h>
#include <memory/pmm.h>
#include <memory/vmm.h>
#include <initramfs/initramfs.h>
#include <iommu/init.h>
#include <irq/irq.h>
#include <pci/host_bridge.h>
#include <proc/capabilities.h>
#include <proc/elf_loader.h>
#include <proc/init.h>
#include <proc/process.h>
#include <proc/task.h>
#include <sched/sched.h>
#include <smp/smp.h>
#include "ipc/channel.h"
#include "ipc/notification.h"

#define _CONSOLE_LOG_SUBJECT "kmain"

// Give initd a range, if this machine has it.
static void grant_range(struct process* proc, cap_ptr_t slot,
                        struct memory_range range, uint8_t rights) {
  if (range.size != 0) {
    struct capability cap = memory_range_to_cap(range, rights);
    cap_table_insert(&proc->capabilities, slot, &cap, NULL);
  }
}

static void init_userspace(const struct device_discovery_info* discovery) {
  const void* initd_bin = NULL;
  size_t initd_size = 0;
  if (initramfs_find_file("initd", &initd_bin, &initd_size) != 0) {
    kpanic("Failed to find init task in initramfs.\n");
  }

  struct process* proc = process_create(memory_budget_root());
  if (proc == NULL) {
    kpanic("Failed to create initd process.\n");
  }

  struct elf_load_result load_result;
  if (elf_load_bootstrap(proc, initd_bin, initd_size, &load_result) !=
      ELF_LOAD_OK) {
    kpanic("Failed to load bootstrap initd ELF binary.\n");
  }

  struct task* task = task_create(proc, load_result.entry_point, 0);
  if (task == NULL) {
    kpanic("Failed to create initd task.\n");
  }

  struct capability cap_vspace = {
      .type = CAP_TYPE_VSPACE,
      .rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_GRANT,
      .badge = proc->pid,
      .object = proc,
  };
  process_retain(proc);
  cap_table_insert(&proc->capabilities, CAP_SLOT_VSPACE, &cap_vspace, NULL);

  struct capability cap_cnode = {
      .type = CAP_TYPE_CNODE,
      .rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_GRANT,
      .badge = proc->pid,
      .object = &proc->capabilities,
  };
  process_retain(proc);
  cap_table_insert(&proc->capabilities, CAP_SLOT_CNODE, &cap_cnode, NULL);

  struct capability cap_task = {
      .type = CAP_TYPE_TASK,
      .rights =
          CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_CALL | CAP_RIGHT_GRANT,
      .badge = task->tid,
      .object = task,
  };
  cap_table_insert(&proc->capabilities, CAP_SLOT_TASK, &cap_task, NULL);

  uintptr_t initramfs;
  size_t initramfs_size;
  if (get_initramfs_addr(discovery, &initramfs, &initramfs_size) == 0) {
    struct memory_range range = {.phys = arch_virt_to_phys(initramfs),
                                 .size = initramfs_size};
    grant_range(proc, CAP_SLOT_INITRAMFS, range, CAP_RIGHT_READ);
  }
  const uint8_t device_rights =
      CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_GRANT;
  struct capability cap_devices = {.type = CAP_TYPE_DEVICE_MEMORY,
                                   .rights = device_rights};
  cap_table_insert(&proc->capabilities, CAP_SLOT_DEVICE_MEMORY, &cap_devices,
                   NULL);
  struct capability cap_power = {.type = CAP_TYPE_POWER,
                                 .rights = CAP_RIGHT_WRITE};
  cap_table_insert(&proc->capabilities, CAP_SLOT_POWER, &cap_power, NULL);
  const struct pci_host_bridge* bridge = pci_find_host_bridge(discovery);
  if (bridge != NULL) {
    grant_range(proc, CAP_SLOT_PCI_CONFIG, bridge->config, device_rights);
    grant_range(proc, CAP_SLOT_PCI_MEMORY, bridge->memory, device_rights);
    grant_range(proc, CAP_SLOT_PCI_MEMORY64, bridge->memory64, device_rights);
    struct capability cap_bridge = {
        .type = CAP_TYPE_PCI_HOST_BRIDGE,
        .rights = device_rights,
        .object = (void*)bridge,
    };
    cap_table_insert(&proc->capabilities, CAP_SLOT_PCI_BRIDGE, &cap_bridge,
                     NULL);
  }

  const struct fdt_header* dtb =
      (const struct fdt_header*)arch_phys_to_virt(discovery->dtb_phys);
  struct memory_range device_tree = {
      .phys = discovery->dtb_phys,
      .size = be32toh((const uint8_t*)&dtb->totalsize),
  };
  grant_range(proc, CAP_SLOT_DEVICE_TREE, device_tree, CAP_RIGHT_READ);
  struct irq_range lines = irq_all_lines();
  if (lines.count != 0) {
    struct capability cap_lines = irq_range_to_cap(lines, device_rights);
    cap_table_insert(&proc->capabilities, CAP_SLOT_IRQ_LINES, &cap_lines, NULL);
  }

  memory_budget_limit_root();

  console_log(_CONSOLE_LOG_SUBJECT,
              "Scheduling init task (tid=%zu, entry=0x%zx).\n", task->tid,
              (size_t)load_result.entry_point);
  if (!task_start(task, 0)) {
    kpanic("Failed to start initd.\n");
  }
  process_release(proc);
}

void kmain(struct entry_info entry_info) {
  console_log(_CONSOLE_LOG_SUBJECT, "Entered kmain.\n");

  init_virtual_memory(entry_info.device_discovery);

  iommu_init(&entry_info.device_discovery);

  initramfs_load(&entry_info.device_discovery);

  smp_init(&entry_info.device_discovery, entry_info.boot_cpu_hardware_id);

  irq_init(&entry_info.device_discovery, entry_info.boot_cpu_hardware_id);

  if (init_kernel_stacks() != 0) {
    kpanic("Failed to initialise kernel stacks.\n");
  }
  init_proc_system();
  if (init_channels() != 0 || init_notifications() != 0) {
    kpanic("Failed to initialise IPC.\n");
  }

  sched_init();

  init_userspace(&entry_info.device_discovery);

  sched_start();

  console_log(_CONSOLE_LOG_SUBJECT, "Reached end of kmain.\n");

  arch_panic_halt();
}
