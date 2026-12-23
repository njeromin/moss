#include <iommu/iommu.h>

#include <stdbool.h>

static struct iommu* instances;

void iommu_register(struct iommu* iommu) {
  iommu->next = instances;
  instances = iommu;
}

struct iommu* iommu_find(uint32_t firmware_id) {
  for (struct iommu* iommu = instances; iommu != NULL; iommu = iommu->next) {
    if (iommu->firmware_id == firmware_id) {
      return iommu;
    }
  }
  return NULL;
}

static bool range_valid(const struct iommu_domain* domain, uint64_t iova,
                        size_t size) {
  if (domain == NULL || size == 0) {
    return false;
  }
  const struct iommu* iommu = domain->iommu;
  return ((iova | size) & (iommu->page_size - 1)) == 0 &&
         iova <= iommu->iova_last && size - 1 <= iommu->iova_last - iova;
}

enum iommu_result iommu_domain_create(struct iommu* iommu,
                                      struct memory_budget* budget,
                                      struct iommu_domain** out) {
  if (iommu == NULL || iommu->ops == NULL || out == NULL ||
      iommu->page_size == 0 ||
      (iommu->page_size & (iommu->page_size - 1)) != 0) {
    return IOMMU_ERROR_INVALID_INPUT;
  }
  *out = NULL;
  struct iommu_domain* domain;
  enum iommu_result result = iommu->ops->domain_create(iommu, budget, &domain);
  if (result != IOMMU_OK) {
    return result;
  }
  domain->iommu = iommu;
  domain->budget = budget;
  *out = domain;
  return IOMMU_OK;
}

void iommu_domain_destroy(struct iommu_domain* domain) {
  if (domain != NULL) {
    domain->iommu->ops->domain_destroy(domain);
  }
}

enum iommu_result iommu_attach(struct iommu_domain* domain, uint32_t id) {
  if (domain == NULL) {
    return IOMMU_ERROR_INVALID_INPUT;
  }
  return domain->iommu->ops->attach(domain, id);
}

enum iommu_result iommu_detach(struct iommu_domain* domain, uint32_t id) {
  if (domain == NULL) {
    return IOMMU_ERROR_INVALID_INPUT;
  }
  return domain->iommu->ops->detach(domain, id);
}

enum iommu_result iommu_map(struct iommu_domain* domain, uint64_t iova,
                            phys_addr_t phys, size_t size,
                            unsigned permissions) {
  if (!range_valid(domain, iova, size) ||
      (phys & (domain->iommu->page_size - 1)) != 0 ||
      size - 1 > UINTPTR_MAX - phys || permissions == 0 ||
      (permissions & ~(unsigned)(IOMMU_READ | IOMMU_WRITE)) != 0) {
    return IOMMU_ERROR_INVALID_INPUT;
  }
  return domain->iommu->ops->map(domain, iova, phys, size, permissions);
}

enum iommu_result iommu_unmap(struct iommu_domain* domain, uint64_t iova,
                              size_t size) {
  if (!range_valid(domain, iova, size)) {
    return IOMMU_ERROR_INVALID_INPUT;
  }
  return domain->iommu->ops->unmap(domain, iova, size);
}
