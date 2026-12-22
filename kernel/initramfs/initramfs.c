#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <arch/memory/layout.h>
#include <common/cpio.h>
#include <common/fdt.h>
#include <core/console.h>
#include <initramfs/initramfs.h>

#define _CONSOLE_LOG_SUBJECT "initramfs"

static uintptr_t s_initramfs_base = 0;
static size_t s_initramfs_size = 0;

int get_initramfs_addr(const struct device_discovery_info* discovery,
                       uintptr_t* out_addr, size_t* out_size) {
  if (discovery == NULL || out_addr == NULL) {
    return -1;
  }

  if (discovery->dtb_phys == 0 || discovery->dtb_size == 0) {
    return -1;
  }

  const void* dtb = (const void*)arch_phys_to_virt(discovery->dtb_phys);
  if (fdt_check_full(dtb, discovery->dtb_size) != 0) {
    return -1;
  }

  struct fdt_node root;
  if (fdt_root(dtb, &root) != 0) {
    return -1;
  }

  struct fdt_node child;
  if (fdt_first_child(dtb, &root, &child) != 0) {
    return -1;
  }

  bool found_chosen = false;
  do {
    if (fdt_node_name_is(dtb, &child, "chosen")) {
      found_chosen = true;
      break;
    }
  } while (fdt_next_sibling(dtb, &child, &child) == 0);

  if (!found_chosen) {
    return -1;
  }

  uint64_t start = 0;
  uint64_t end = 0;
  if (fdt_property_u64(dtb, &child, "linux,initrd-start", &start) != 0 ||
      fdt_property_u64(dtb, &child, "linux,initrd-end", &end) != 0) {
    return -1;
  }

  if (end <= start) {
    return -1;
  }

  *out_addr = arch_phys_to_virt((uintptr_t)start);
  if (out_size != NULL) {
    *out_size = (size_t)(end - start);
  }

  return 0;
}

int initramfs_load(const struct device_discovery_info* device_discovery_info) {
  if (get_initramfs_addr(device_discovery_info, &s_initramfs_base,
                         &s_initramfs_size) != 0) {
    console_log(_CONSOLE_LOG_SUBJECT, "No initramfs found in device tree.\n");
    return -1;
  }

  console_log(_CONSOLE_LOG_SUBJECT,
              "Found initramfs at virtual 0x%zx (size %zu bytes).\n",
              s_initramfs_base, s_initramfs_size);

  size_t offset = 0;
  size_t file_count = 0;
  struct cpio_file file;
  int result;
  while ((result = cpio_next((const void*)s_initramfs_base, s_initramfs_size,
                             &offset, &file)) == 1) {
    file_count++;
  }
  if (result != 0) {
    console_log(_CONSOLE_LOG_SUBJECT, "Malformed initramfs archive.\n");
    return -1;
  }

  console_log(_CONSOLE_LOG_SUBJECT, "Loaded initramfs (%zu files).\n",
              file_count);
  return 0;
}

int initramfs_find_file(const char* name, const void** out_data,
                        size_t* out_size) {
  struct cpio_file file;
  if (s_initramfs_base == 0 || name == NULL || out_data == NULL ||
      cpio_find((const void*)s_initramfs_base, s_initramfs_size, name, &file) !=
          0) {
    return -1;
  }
  *out_data = file.data;
  if (out_size != NULL) {
    *out_size = file.size;
  }
  return 0;
}
