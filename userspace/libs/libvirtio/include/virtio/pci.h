#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Virtio 1.x PCI transport.

#define VIRTIO_F_VERSION_1 (1ULL << 32)
// The device goes through the IOMMU, like any other.
#define VIRTIO_F_ACCESS_PLATFORM (1ULL << 33)
// The device needs the fences which real hardware does.
#define VIRTIO_F_ORDER_PLATFORM (1ULL << 36)

#define VIRTIO_ISR_CONFIG 0x2

struct virtio_common_config {
  uint32_t device_feature_select;
  uint32_t device_feature;
  uint32_t driver_feature_select;
  uint32_t driver_feature;
  uint16_t config_msix_vector;
  uint16_t queue_count;
  uint8_t device_status;
  uint8_t config_generation;
  uint16_t queue_select;
  uint16_t queue_size;
  uint16_t queue_msix_vector;
  uint16_t queue_enable;
  uint16_t queue_notify_offset;
  uint32_t queue_descriptors[2];
  uint32_t queue_driver[2];
  uint32_t queue_device[2];
};

struct virtio_device {
  volatile struct virtio_common_config* common;
  volatile uint8_t* isr;
  volatile uint8_t* config;  // Specific to the type of device.
  size_t config_size;
  volatile uint8_t* notify;
  size_t notify_size;
  uint32_t notify_multiplier;
};

// These return a syscall error code.

// Map the registers, described by the device's configuration space, and reset it.
int virtio_open(struct virtio_device* device);
// Agree on features. Fails if the device does not offer all of the required ones.
int virtio_negotiate(const struct virtio_device* device, uint64_t required,
                     uint64_t optional, uint64_t* accepted);
// Largest size of a queue, or zero if it does not exist.
uint16_t virtio_queue_max_size(const struct virtio_device* device,
                               uint16_t queue);
// Enable a queue, whose parts are at the given device addresses.
int virtio_queue_enable(const struct virtio_device* device, uint16_t queue,
                        uint16_t size, uint64_t descriptors,
                        uint64_t driver_area, uint64_t device_area,
                        volatile uint16_t** notify);
void virtio_start(const struct virtio_device* device);
// Whether the device has hit an error which it can only recover from by a reset.
bool virtio_needs_reset(const struct virtio_device* device);
// Stop the device. It does not access memory any more afterwards. Returns whether
// it responded.
bool virtio_reset(const struct virtio_device* device);
