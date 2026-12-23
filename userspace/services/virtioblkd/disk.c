#include "disk.h"

#include <io.h>
#include <stddef.h>
#include <syscall.h>
#include <vm.h>
#include <pci/driver.h>
#include "virtio_pci.h"

#define FEATURE_SIZE_MAX (1ULL << 1)
#define FEATURE_READ_ONLY (1ULL << 5)
#define FEATURE_BLOCK_SIZE (1ULL << 6)
#define FEATURE_FLUSH (1ULL << 9)

#define SECTOR_SIZE 512
#define MAX_BLOCK_SIZE 65536
// Keeps one request from holding up the others for long.
#define MAX_TRANSFER (1024 * 1024)

#define QUEUE 0
// Each request has fixed descriptors for its header, data and status.
#define REQUEST_DESCRIPTORS 3
#define MAX_QUEUE_SIZE 64

#define DESCRIPTOR_NEXT 1
#define DESCRIPTOR_DEVICE_WRITES 2

// Device-specific registers. Fields after the first need a feature.
struct block_config {
  uint32_t capacity[2];
  uint32_t size_max;
  uint32_t segment_max;
  uint32_t geometry;
  uint32_t block_size;
};

struct descriptor {
  uint64_t address;
  uint32_t length;
  uint16_t flags;
  uint16_t next;
};

struct request_header {
  uint32_t type;
  uint32_t reserved;
  uint64_t sector;
};

// The device can only read this page...
struct driver_page {
  struct descriptor descriptors[MAX_QUEUE_SIZE];

  struct {
    uint16_t flags;
    uint16_t index;
    uint16_t ring[MAX_QUEUE_SIZE];
  } available;
  _Alignas(16) struct request_header headers[DISK_MAX_REQUESTS];
};

// ...and can only write this one, so nothing in it can be trusted.
struct device_page {
  struct {
    uint16_t flags;
    uint16_t index;

    struct {
      uint32_t id;
      uint32_t length;
    } ring[MAX_QUEUE_SIZE];
  } used;

  uint8_t status[DISK_MAX_REQUESTS];
};

_Static_assert(sizeof(struct driver_page) <= FRAME_SIZE, "one page");
_Static_assert(sizeof(struct device_page) <= FRAME_SIZE, "one page");
_Static_assert(DISK_MAX_REQUESTS* REQUEST_DESCRIPTORS <= MAX_QUEUE_SIZE,
               "every request has its own descriptors");

static volatile struct driver_page* driver_page;
static volatile struct device_page* device_page;

static struct virtio_device device;
static volatile uint16_t* notify;
static uint64_t driver_address;
static uint64_t device_address;
static uint64_t features;
static uint64_t sectors;
static uint32_t block_size;
static uint32_t max_transfer;
static uint16_t queue_size;
static uint16_t next_available;
static uint16_t next_used;
static unsigned max_requests;
static bool in_use[DISK_MAX_REQUESTS];
static unsigned in_flight;
static bool failed;

static void read_capacity(void) {
  volatile struct block_config* config =
      (volatile struct block_config*)device.config;
  uint8_t generation;
  // It may change between reading the halves.
  do {
    generation = device.common->config_generation;
    io_fence();
    sectors = config->capacity[0] | ((uint64_t)config->capacity[1] << 32);
    io_fence();
  } while (generation != device.common->config_generation);
  sectors -= sectors % (block_size / SECTOR_SIZE);
}

// Find out which requests the device accepts.
static int read_limits(void) {
  volatile struct block_config* config =
      (volatile struct block_config*)device.config;
  block_size = SECTOR_SIZE;
  if (features & FEATURE_BLOCK_SIZE) {
    if (device.config_size <
        offsetof(struct block_config, block_size) + sizeof(uint32_t)) {
      return SYS_ERR_UNSUPPORTED;
    }
    block_size = config->block_size;
  }
  max_transfer = MAX_TRANSFER;
  if (features & FEATURE_SIZE_MAX) {
    if (device.config_size <
        offsetof(struct block_config, size_max) + sizeof(uint32_t)) {
      return SYS_ERR_UNSUPPORTED;
    }
    // This limits a descriptor, and each request has one for its data.
    uint32_t size_max = config->size_max;
    max_transfer = size_max < MAX_TRANSFER ? size_max : MAX_TRANSFER;
  }
  if (block_size < SECTOR_SIZE || block_size > MAX_BLOCK_SIZE ||
      (block_size & (block_size - 1)) != 0 || max_transfer < block_size) {
    return SYS_ERR_UNSUPPORTED;
  }
  max_transfer -= max_transfer % block_size;
  return SYS_OK;
}

static int map_queue(void) {
  uint32_t frame;
  uint32_t mapping;
  int err = sys_frame_alloc(2, CAP_SLOT_ANY, &frame);
  if (err != SYS_OK) {
    return err;
  }
  void* pages;
  err = vm_map(frame, 0, MAP_TO_END, PROT_READ | PROT_WRITE, &pages);
  if (err == SYS_OK) {
    driver_page = pages;
    device_page = (void*)((uint8_t*)pages + FRAME_SIZE);
    err = sys_dma_map(PCI_DRIVER_SLOT_DMA, frame, 0, FRAME_SIZE, PROT_READ,
                      CAP_SLOT_ANY, &mapping);
  }
  if (err == SYS_OK) {
    err = sys_dma_mapping_info(mapping, &driver_address);
  }
  if (err == SYS_OK) {
    err = sys_dma_map(PCI_DRIVER_SLOT_DMA, frame, FRAME_SIZE, FRAME_SIZE,
                      PROT_WRITE, CAP_SLOT_ANY, &mapping);
  }
  if (err == SYS_OK) {
    err = sys_dma_mapping_info(mapping, &device_address);
  }
  sys_cap_delete(frame);
  return err;
}

int disk_open(void) {
  int err = virtio_open(&device);
  if (err != SYS_OK) {
    return err;
  }
  if (device.config_size < sizeof(((struct block_config*)NULL)->capacity)) {
    return SYS_ERR_UNSUPPORTED;
  }
  err = virtio_negotiate(&device, VIRTIO_F_VERSION_1 | VIRTIO_F_ACCESS_PLATFORM,
                         VIRTIO_F_ORDER_PLATFORM | FEATURE_READ_ONLY |
                             FEATURE_FLUSH | FEATURE_BLOCK_SIZE |
                             FEATURE_SIZE_MAX,
                         &features);
  if (err != SYS_OK) {
    return err;
  }

  err = read_limits();
  if (err != SYS_OK) {
    return err;
  }

  // Queue sizes are powers of two.
  queue_size = virtio_queue_max_size(&device, QUEUE);
  if (queue_size > MAX_QUEUE_SIZE) {
    queue_size = MAX_QUEUE_SIZE;
  }
  max_requests = queue_size / REQUEST_DESCRIPTORS;
  if (max_requests > DISK_MAX_REQUESTS) {
    max_requests = DISK_MAX_REQUESTS;
  }
  if (max_requests == 0) {
    return SYS_ERR_UNSUPPORTED;
  }
  err = map_queue();
  if (err != SYS_OK) {
    return err;
  }
  err = virtio_queue_enable(
      &device, QUEUE, queue_size,
      driver_address + offsetof(struct driver_page, descriptors),
      driver_address + offsetof(struct driver_page, available),
      device_address + offsetof(struct device_page, used), &notify);
  if (err != SYS_OK) {
    return err;
  }
  read_capacity();
  virtio_start(&device);
  return SYS_OK;
}

void disk_close(void) {
  virtio_reset(&device);
}

uint64_t disk_sectors(void) {
  return sectors;
}

uint32_t disk_block_size(void) {
  return block_size;
}

uint32_t disk_max_transfer(void) {
  return max_transfer;
}

bool disk_read_only(void) {
  return (features & FEATURE_READ_ONLY) != 0;
}

bool disk_caches_writes(void) {
  return (features & FEATURE_FLUSH) != 0;
}

bool disk_ready(void) {
  return in_flight < max_requests;
}

unsigned disk_in_flight(void) {
  return in_flight;
}

bool disk_failed(void) {
  return failed;
}

unsigned disk_start(enum disk_operation operation, uint64_t sector,
                    uint64_t address, uint32_t length) {
  unsigned request = 0;
  while (in_use[request]) {
    ++request;
  }
  in_use[request] = true;
  ++in_flight;
  device_page->status[request] = UINT8_MAX;
  volatile struct request_header* header = &driver_page->headers[request];
  header->type = operation;
  header->sector = sector;
  uint16_t head = (uint16_t)(request * REQUEST_DESCRIPTORS);
  volatile struct descriptor* descriptors = &driver_page->descriptors[head];
  descriptors[0].address = driver_address +
                           offsetof(struct driver_page, headers) +
                           request * sizeof(*header);
  descriptors[0].length = sizeof(*header);
  descriptors[0].flags = DESCRIPTOR_NEXT;
  descriptors[0].next = head + (operation == DISK_FLUSH ? 2 : 1);
  descriptors[1].address = address;
  descriptors[1].length = length;
  descriptors[1].flags =
      DESCRIPTOR_NEXT | (operation == DISK_READ ? DESCRIPTOR_DEVICE_WRITES : 0);
  descriptors[1].next = head + 2;
  descriptors[2].address =
      device_address + offsetof(struct device_page, status) + request;
  descriptors[2].length = 1;
  descriptors[2].flags = DESCRIPTOR_DEVICE_WRITES;

  driver_page->available.ring[next_available % queue_size] = head;
  io_fence();
  driver_page->available.index = ++next_available;
  io_fence();
  *notify = QUEUE;
  return request;
}

static void fail(void) {
  failed = true;
  virtio_reset(&device);
}

void disk_interrupt(void) {
  // Reading this makes the device stop interrupting.
  uint8_t cause = *device.isr;
  io_fence();
  if (failed || !(cause & VIRTIO_ISR_CONFIG)) {
    return;
  }
  if (virtio_needs_reset(&device)) {
    fail();
  } else {
    read_capacity();
  }
}

static bool complete(unsigned request, bool ok, struct disk_completion* out) {
  in_use[request] = false;
  --in_flight;
  *out = (struct disk_completion){.request = request, .ok = ok};
  return true;
}

bool disk_finish(struct disk_completion* out) {
  if (!failed && device_page->used.index != next_used) {
    io_fence();
    uint32_t head = device_page->used.ring[next_used % queue_size].id;
    unsigned request = head / REQUEST_DESCRIPTORS;
    if (head % REQUEST_DESCRIPTORS == 0 && request < max_requests &&
        in_use[request]) {
      ++next_used;
      return complete(request, device_page->status[request] == 0, out);
    }
    fail();  // The device has lost track of its requests.
  }
  if (failed) {
    for (unsigned i = 0; i < max_requests; ++i) {
      if (in_use[i]) {
        return complete(i, false, out);
      }
    }
  }
  return false;
}
