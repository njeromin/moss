#include <iommu/fdt.h>

#include <stddef.h>
#include <common/endian.h>

#define MAP_ENTRY_SIZE (4 * sizeof(uint32_t))

enum iommu_fdt_result iommu_fdt_pci_endpoint(const void* dtb,
                                             const struct fdt_node* bridge,
                                             uint16_t requester_id,
                                             struct iommu_endpoint* out) {
  if (dtb == NULL || bridge == NULL || out == NULL) {
    return IOMMU_FDT_INVALID;
  }
  const void* data;
  size_t size;
  if (fdt_get_property(dtb, bridge, "iommu-map", &data, &size) != 0) {
    return IOMMU_FDT_DIRECT;
  }
  if (size % MAP_ENTRY_SIZE != 0) {
    return IOMMU_FDT_INVALID;
  }

  uint32_t id = requester_id;
  const void* mask;
  size_t mask_size;
  if (fdt_get_property(dtb, bridge, "iommu-map-mask", &mask, &mask_size) == 0) {
    if (mask_size != sizeof(uint32_t)) {
      return IOMMU_FDT_INVALID;
    }
    id &= be32toh(mask);
  }

  // Each entry is <requester-base, IOMMU phandle, IOMMU ID base, length>.
  const uint8_t* entry = data;
  for (size_t offset = 0; offset < size; offset += MAP_ENTRY_SIZE) {
    uint32_t base = be32toh(entry + offset);
    uint32_t length = be32toh(entry + offset + 12);
    if (id < base || id - base >= length) {
      continue;
    }
    out->iommu = iommu_find(be32toh(entry + offset + 4));
    out->id = be32toh(entry + offset + 8) + (id - base);
    return IOMMU_FDT_TRANSLATED;
  }
  return IOMMU_FDT_DIRECT;
}
