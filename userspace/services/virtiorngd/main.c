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

#define MAX_CLIENTS 16
#define WAKE_INTERRUPT (1ULL << 0)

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

struct client {
  uint32_t channel;
  bool active;
};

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
static size_t pending_client;
static struct client clients[MAX_CLIENTS];

static uint64_t client_bit(size_t index) {
  return 1ULL << (1 + index);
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

static void send_reply(size_t index, uint32_t id, int32_t status,
                       const volatile uint8_t* data, uint32_t len) {
  if (!clients[index].active) {
    return;
  }
  struct rng_reply reply = {
      .id = id,
      .status = status,
      .length = len,
  };
  for (uint32_t i = 0; i < len && i < RNG_MAX_BYTES; ++i) {
    reply.data[i] = data[i];
  }
  sys_channel_write(clients[index].channel, &reply, sizeof(reply), NULL, 0);
}

static void close_client(size_t index) {
  if (!clients[index].active) {
    return;
  }
  sys_cap_delete(clients[index].channel);
  clients[index].active = false;
}

static int add_client(uint32_t wake, uint32_t channel) {
  for (size_t i = 0; i < MAX_CLIENTS; ++i) {
    if (clients[i].active) {
      continue;
    }
    int err = sys_channel_bind(channel, SIGNAL_READABLE | SIGNAL_PEER_CLOSED,
                               wake, client_bit(i));
    if (err != SYS_OK) {
      sys_cap_delete(channel);
      return RNG_ERR_IO;
    }
    clients[i] = (struct client){.channel = channel, .active = true};
    return RNG_OK;
  }
  sys_cap_delete(channel);
  return RNG_ERR_BUSY;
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
    send_reply(pending_client, pending_id, RNG_ERR_IO, NULL, 0);
    return;
  }
  if (len > requested_len) {
    len = requested_len;
  }
  send_reply(pending_client, pending_id, RNG_OK, device_page->entropy, len);
}

static void delete_caps(const uint32_t* caps, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    sys_cap_delete(caps[i]);
  }
}

static void handle_client(uint32_t wake, size_t index) {
  _Alignas(
      struct rng_request) static uint8_t message[CHANNEL_MAX_MESSAGE_BYTES];
  uint32_t caps[CHANNEL_MAX_MESSAGE_CAPS];
  size_t size = 0;
  size_t cap_count = 0;
  for (;;) {
    int err = sys_channel_read(clients[index].channel, message, sizeof(message),
                               &size, caps, CHANNEL_MAX_MESSAGE_CAPS,
                               &cap_count);
    if (err != SYS_OK) {
      if (err != SYS_ERR_WOULD_BLOCK) {
        close_client(index);
      }
      return;
    }
    if (size != sizeof(struct rng_request)) {
      delete_caps(caps, cap_count);
      uint32_t id = size >= sizeof(uint32_t)
                        ? ((const struct rng_request*)message)->id
                        : 0;
      send_reply(index, id, RNG_ERR_INVALID, NULL, 0);
      continue;
    }
    const struct rng_request* request = (const struct rng_request*)message;
    if (request->op == RNG_OP_CLONE) {
      if (cap_count != 1) {
        delete_caps(caps, cap_count);
        send_reply(index, request->id, RNG_ERR_INVALID, NULL, 0);
        continue;
      }
      int status = add_client(wake, caps[0]);
      send_reply(index, request->id, status, NULL, 0);
      continue;
    }
    delete_caps(caps, cap_count);
    if (request->op != RNG_OP_READ || cap_count != 0 ||
        request->length == 0 || request->length > RNG_MAX_BYTES) {
      send_reply(index, request->id, RNG_ERR_INVALID, NULL, 0);
      continue;
    }
    if (in_flight) {
      send_reply(index, request->id, RNG_ERR_BUSY, NULL, 0);
      continue;
    }
    pending_id = request->id;
    pending_client = index;
    submit_request(request->length);
  }
}

static bool any_client_active(void) {
  for (size_t i = 0; i < MAX_CLIENTS; ++i) {
    if (clients[i].active) {
      return true;
    }
  }
  return false;
}

static int serve(uint32_t wake) {
  int err = sys_irq_bind(PCI_DRIVER_SLOT_IRQ, wake, WAKE_INTERRUPT);
  if (err == SYS_OK) {
    err = sys_irq_ack(PCI_DRIVER_SLOT_IRQ);
  }
  if (err != SYS_OK) {
    sys_cap_delete(PCI_DRIVER_SLOT_CLIENT);
    return err;
  }
  if (add_client(wake, PCI_DRIVER_SLOT_CLIENT) != RNG_OK) {
    return SYS_ERR_NO_MEM;
  }

  while (err == SYS_OK && (any_client_active() || in_flight)) {
    uint64_t bits = 0;
    err = sys_notification_wait(wake, TIMEOUT_FOREVER, &bits);
    if (err != SYS_OK) {
      break;
    }
    if (bits & WAKE_INTERRUPT) {
      handle_interrupt();
      sys_irq_ack(PCI_DRIVER_SLOT_IRQ);
    }
    for (size_t i = 0; i < MAX_CLIENTS; ++i) {
      if ((bits & client_bit(i)) && clients[i].active) {
        handle_client(wake, i);
      }
    }
  }
  for (size_t i = 0; i < MAX_CLIENTS; ++i) {
    close_client(i);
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
  } else {
    if (err == SYS_ERR_UNSUPPORTED) {
      log_line("virtiorngd: device is not supported, or would bypass the IOMMU");
    }
    // Exiting does not close it, so tell the client.
    sys_cap_delete(PCI_DRIVER_SLOT_CLIENT);
  }
  if (err != SYS_OK) {
    log_line("virtiorngd: stopped (error -%u)", (unsigned)-err);
  }
  return err != SYS_OK;
}
