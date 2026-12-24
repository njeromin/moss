#include <io.h>
#include <log.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <syscall.h>
#include <vm.h>
#include <pci/driver.h>
#include <rng/protocol.h>
#include <virtio/pci.h>

#define QUEUE 0

#define WAKE_INTERRUPT (1ULL << 0)
#define WAKE_CLIENT (1ULL << 1)

#define MAX_QUEUE_SIZE 8  // virtio-rng only needs 1 request at a time
#define DESCRIPTOR_DEVICE_WRITES 2
#define ENTROPY_BYTES RNG_MAX_BYTES

struct virtq_desc {
  uint64_t address;
  uint32_t length;
  uint16_t flags;
  uint16_t next;
};

struct virtq_used_elem {
  uint32_t id;
  uint32_t length;
};

// Device has PROT_READ only on this page.
struct driver_page {
  struct virtq_desc descriptors[MAX_QUEUE_SIZE];

  struct {
    uint16_t flags;
    uint16_t index;
    uint16_t ring[MAX_QUEUE_SIZE];
  } available;
};

// Device has PROT_WRITE only on this page (never trust values read from it).
struct device_page {
  struct {
    uint16_t flags;
    uint16_t index;
    struct virtq_used_elem ring[MAX_QUEUE_SIZE];
  } used;

  uint8_t entropy[ENTROPY_BYTES];
};

_Static_assert(sizeof(struct driver_page) <= FRAME_SIZE, "one page");
_Static_assert(sizeof(struct device_page) <= FRAME_SIZE, "one page");

static volatile struct driver_page* driver_page;
static volatile struct device_page* device_page;
static uint64_t driver_address;
static uint64_t device_address;
static uint16_t queue_size;

static struct virtio_device device;
static volatile uint16_t* notify;
static uint64_t features;
static uint16_t next_available;
static uint16_t next_used;
static bool in_flight;
static uint32_t requested_len;
static uint32_t pending_id;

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
    // Page 0: device can only read descriptors + available ring.
    err = sys_dma_map(PCI_DRIVER_SLOT_DMA, frame, 0, FRAME_SIZE, PROT_READ,
                      CAP_SLOT_ANY, &mapping);
  }
  if (err == SYS_OK) {
    err = sys_dma_mapping_info(mapping, &driver_address);
  }
  if (err == SYS_OK) {
    // Page 1: device can only write used ring + entropy buffer.
    err = sys_dma_map(PCI_DRIVER_SLOT_DMA, frame, FRAME_SIZE, FRAME_SIZE,
                      PROT_WRITE, CAP_SLOT_ANY, &mapping);
  }
  if (err == SYS_OK) {
    err = sys_dma_mapping_info(mapping, &device_address);
  }

  sys_cap_delete(frame);  // The VM and DMA mappings keep their own references.
  return err;
}

static int rng_open(void) {
  int err = virtio_open(&device);
  if (err != SYS_OK) {
    return err;
  }
  err = virtio_negotiate(&device, VIRTIO_F_VERSION_1 | VIRTIO_F_ACCESS_PLATFORM,
                         VIRTIO_F_ORDER_PLATFORM, &features);
  if (err != SYS_OK) {
    return err;
  }

  queue_size = virtio_queue_max_size(&device, QUEUE);
  if (queue_size == 0) {
    return SYS_ERR_UNSUPPORTED;
  }
  if (queue_size > MAX_QUEUE_SIZE) {
    queue_size = MAX_QUEUE_SIZE;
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

  virtio_start(&device);
  return SYS_OK;
}

static void rng_close(void) {
  virtio_reset(&device);
}

static void submit_request(uint32_t length) {
  if (length > ENTROPY_BYTES) {
    length = ENTROPY_BYTES;
  }
  requested_len = length;
  driver_page->descriptors[0].address =
      device_address + offsetof(struct device_page, entropy);
  driver_page->descriptors[0].length = length;
  driver_page->descriptors[0].flags = DESCRIPTOR_DEVICE_WRITES;
  driver_page->descriptors[0].next = 0;

  driver_page->available.ring[next_available % queue_size] = 0;
  io_fence();
  driver_page->available.index = ++next_available;
  io_fence();
  *notify = QUEUE;
  in_flight = true;
}

static void send_reply(uint32_t id, int32_t status,
                       const volatile uint8_t* data, uint32_t len) {
  struct rng_reply reply = {
      .id = id,
      .status = status,
      .length = len,
  };
  for (uint32_t i = 0; i < len && i < RNG_MAX_BYTES; ++i) {
    reply.data[i] = data[i];
  }
  sys_channel_write(PCI_DRIVER_SLOT_CLIENT, &reply, sizeof(reply), NULL, 0);
}

static void handle_interrupt(void) {
  // Reading ISR clears the interrupt on legacy/wired IRQ lines.
  uint8_t isr = *device.isr;
  io_fence();
  (void)isr;

  if (!in_flight || device_page->used.index == next_used) {
    return;
  }
  io_fence();
  uint32_t slot = next_used % queue_size;
  uint32_t id = device_page->used.ring[slot].id;
  uint32_t len = device_page->used.ring[slot].length;
  ++next_used;
  in_flight = false;

  if (id != 0) {
    log_line("virtiorngd: unexpected used descriptor %u", id);
    send_reply(pending_id, RNG_ERR_IO, NULL, 0);
    return;
  }
  if (len > requested_len) {
    len = requested_len;
  }
  send_reply(pending_id, RNG_OK, device_page->entropy, len);
}

static bool handle_client(void) {
  _Alignas(
      struct rng_request) static uint8_t message[CHANNEL_MAX_MESSAGE_BYTES];
  size_t size = 0;
  size_t cap_count = 0;
  for (;;) {
    int err = sys_channel_read(PCI_DRIVER_SLOT_CLIENT, message, sizeof(message),
                               &size, NULL, 0, &cap_count);
    if (err != SYS_OK) {
      return err != SYS_ERR_WOULD_BLOCK;
    }
    if (size != sizeof(struct rng_request) || cap_count != 0) {
      uint32_t id = size >= sizeof(uint32_t)
                        ? ((const struct rng_request*)message)->id
                        : 0;
      send_reply(id, RNG_ERR_INVALID, NULL, 0);
      continue;
    }
    const struct rng_request* request = (const struct rng_request*)message;
    if (in_flight) {
      send_reply(request->id, RNG_ERR_BUSY, NULL, 0);
      continue;
    }
    if (request->length == 0 || request->length > RNG_MAX_BYTES) {
      send_reply(request->id, RNG_ERR_INVALID, NULL, 0);
      continue;
    }
    pending_id = request->id;
    submit_request(request->length);
  }
}

static int serve(uint32_t wake) {
  int err = sys_irq_bind(PCI_DRIVER_SLOT_IRQ, wake, WAKE_INTERRUPT);
  if (err == SYS_OK) {
    err = sys_irq_ack(PCI_DRIVER_SLOT_IRQ);
  }
  if (err == SYS_OK) {
    err = sys_channel_bind(PCI_DRIVER_SLOT_CLIENT,
                           SIGNAL_READABLE | SIGNAL_PEER_CLOSED, wake,
                           WAKE_CLIENT);
  }
  if (err != SYS_OK) {
    return err;
  }

  bool closed = false;
  while (err == SYS_OK && !(closed && !in_flight)) {
    uint64_t bits = 0;
    err = sys_notification_wait(wake, TIMEOUT_FOREVER, &bits);
    if (err != SYS_OK) {
      break;
    }
    if (bits & WAKE_INTERRUPT) {
      handle_interrupt();
      sys_irq_ack(PCI_DRIVER_SLOT_IRQ);
    }
    if (bits & WAKE_CLIENT) {
      closed = handle_client();
    }
  }
  return err;
}

int main(void) {
  uint32_t wake;
  int err = sys_notification_create(CAP_SLOT_ANY, &wake);
  if (err == SYS_OK) {
    err = rng_open();
  }
  if (err == SYS_OK) {
    log_line("virtiorngd: ready");
    err = serve(wake);
    rng_close();
  } else if (err == SYS_ERR_UNSUPPORTED) {
    log_line("virtiorngd: device is not supported, or would bypass the IOMMU");
  }
  if (err != SYS_OK) {
    log_line("virtiorngd: stopped (error -%u)", (unsigned)-err);
  }
  // Exiting does not close it, so tell the client.
  sys_cap_delete(PCI_DRIVER_SLOT_CLIENT);
  return err != SYS_OK;
}
