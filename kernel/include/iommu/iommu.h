#pragma once

#include <stddef.h>
#include <stdint.h>
#include <arch/memory/paging.h>

enum iommu_result {
  IOMMU_OK = 0,
  IOMMU_ERROR_INVALID_INPUT = -1,
  IOMMU_ERROR_NO_MEMORY = -2,
  IOMMU_ERROR_UNSUPPORTED = -3,
  IOMMU_ERROR_BUSY = -4,
  // The hardware did not complete a request, so its state is unknown.
  IOMMU_ERROR_INTERNAL = -5,
};

// Device access. Hardware which cannot express write-only mappings may also
// grant read access.
enum iommu_permissions {
  IOMMU_READ = 1u << 0,
  IOMMU_WRITE = 1u << 1,
};

struct iommu_ops;
struct memory_budget;

// One hardware instance. Drivers embed this and fill it before publishing it.
struct iommu {
  const struct iommu_ops* ops;
  // Smallest mapping granule; a power of two.
  size_t page_size;
  // Highest usable I/O virtual address, inclusive.
  uint64_t iova_last;
  // How firmware tables refer to this instance, such as its phandle.
  uint32_t firmware_id;
  // Owned by the registry.
  struct iommu* next;
};

// One I/O address space. Drivers embed this; iommu_domain_create() fills it.
struct iommu_domain {
  struct iommu* iommu;
  struct memory_budget* budget;  // Pays for the domain and its tables.
};

// Identifies a device to its IOMMU. Filled by trusted firmware/bus discovery.
// iommu is NULL when the device is behind an IOMMU that is not usable.
struct iommu_endpoint {
  struct iommu* iommu;
  // Requester identifier, such as a RISC-V device_id or an Arm StreamID.
  uint32_t id;
};

// Implemented by hardware drivers, which serialise their own state: operations
// may be called concurrently. Range arguments have already been validated.
// See the wrappers below for the behaviour each operation must provide.
struct iommu_ops {
  enum iommu_result (*domain_create)(struct iommu* iommu,
                                     struct memory_budget* budget,
                                     struct iommu_domain** out);
  void (*domain_destroy)(struct iommu_domain* domain);
  enum iommu_result (*attach)(struct iommu_domain* domain, uint32_t id);
  enum iommu_result (*detach)(struct iommu_domain* domain, uint32_t id);
  enum iommu_result (*map)(struct iommu_domain* domain, uint64_t iova,
                           phys_addr_t phys, size_t size, unsigned permissions);
  enum iommu_result (*unmap)(struct iommu_domain* domain, uint64_t iova,
                             size_t size);
};

// Publish an initialised instance for discovery. Boot only: registration must
// finish before other CPUs look instances up. Instances are never removed.
void iommu_register(struct iommu* iommu);
// Returns NULL when no usable instance has this identifier.
struct iommu* iommu_find(uint32_t firmware_id);

// Create an empty domain: every access from an attached device faults.
enum iommu_result iommu_domain_create(struct iommu* iommu,
                                      struct memory_budget* budget,
                                      struct iommu_domain** out);
// Every device must have been detached successfully.
void iommu_domain_destroy(struct iommu_domain* domain);

// Direct a device's accesses through the domain. A device has at most one
// domain; attaching it again returns IOMMU_ERROR_BUSY. On failure the device
// cannot access memory through this domain.
enum iommu_result iommu_attach(struct iommu_domain* domain, uint32_t id);
// On success the device can no longer access memory through the domain. On
// failure it might, so the domain must be kept.
enum iommu_result iommu_detach(struct iommu_domain* domain, uint32_t id);

// Map a page-aligned range which is not already mapped. Failure may leave part
// of it mapped; the caller must then unmap the whole range.
enum iommu_result iommu_map(struct iommu_domain* domain, uint64_t iova,
                            phys_addr_t phys, size_t size,
                            unsigned permissions);
// Unmap a page-aligned range, ignoring pages which are not mapped. Success
// means cached translations are gone and accesses already accepted by the IOMMU
// are complete. On failure the memory and the IOVA range must not be reused;
// the call may be retried.
enum iommu_result iommu_unmap(struct iommu_domain* domain, uint64_t iova,
                              size_t size);
