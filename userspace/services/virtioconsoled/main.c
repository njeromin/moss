#include <io.h>
#include <log.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <syscall.h>
#include <vm.h>
#include <pci/driver.h>
#include <serial/client.h>
#include <virtio/pci.h>

// Virtio 1.x single-port console driver. Speaks the same control and byte-stream
// protocol as ns16550d (services/serial.h + serial/client.h).

#define QUEUE_RX 0
#define QUEUE_TX 1

#define QUEUE_SIZE 8
#define DESCRIPTOR_DEVICE_WRITES 2

#define RX_CHUNK SERIAL_MAX_INPUT
#define TX_CHUNK 512

#define INPUT_SIZE 4096
#define RETRY_NS 10000000ULL

#define WAKE_INTERRUPT 0x1
#define WAKE_CLIENT 0x2
#define WAKE_CONTROL 0x4

struct virtq_desc {
  uint64_t address;
  uint32_t length;
  uint16_t flags;
  uint16_t next;
};

struct virtq_avail {
  uint16_t flags;
  uint16_t index;
  uint16_t ring[QUEUE_SIZE];
};

struct virtq_used_elem {
  uint32_t id;
  uint32_t length;
};

struct virtq_used {
  uint16_t flags;
  uint16_t index;
  struct virtq_used_elem ring[QUEUE_SIZE];
};

// Device has PROT_READ only on this page.
struct driver_page {
  struct virtq_desc rx_desc[QUEUE_SIZE];
  struct virtq_avail rx_avail;
  struct virtq_desc tx_desc[QUEUE_SIZE];
  struct virtq_avail tx_avail;
  uint8_t tx_data[TX_CHUNK];
};

// Device has PROT_WRITE only on this page.
struct device_page {
  struct virtq_used rx_used;
  struct virtq_used tx_used;
  uint8_t rx_data[QUEUE_SIZE][RX_CHUNK];
};

_Static_assert(sizeof(struct driver_page) <= FRAME_SIZE, "one page");
_Static_assert(sizeof(struct device_page) <= FRAME_SIZE, "one page");

static struct virtio_device device;
static volatile struct driver_page* driver_page;
static volatile struct device_page* device_page;
static uint64_t driver_address;
static uint64_t device_address;
static volatile uint16_t* rx_notify;
static volatile uint16_t* tx_notify;
static uint16_t rx_size;
static uint16_t tx_size;
static uint16_t rx_avail_index;
static uint16_t rx_used_index;
static uint16_t tx_avail_index;
static uint16_t tx_used_index;
static bool tx_in_flight;

static uint8_t input[INPUT_SIZE];
static size_t input_first;
static size_t input_count;

static uint8_t output[CHANNEL_MAX_MESSAGE_BYTES];
static size_t output_sent;
static size_t output_size;

static uint32_t wake;
static uint32_t client = CAP_SLOT_NULL;
static bool client_closed;
static bool control_closed;

static int map_queues(void) {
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

static void post_rx(uint16_t slot) {
  driver_page->rx_desc[slot].address =
      device_address + offsetof(struct device_page, rx_data) +
      (uint64_t)slot * RX_CHUNK;
  driver_page->rx_desc[slot].length = RX_CHUNK;
  driver_page->rx_desc[slot].flags = DESCRIPTOR_DEVICE_WRITES;
  driver_page->rx_desc[slot].next = 0;

  driver_page->rx_avail.ring[rx_avail_index % rx_size] = slot;
  io_fence();
  driver_page->rx_avail.index = ++rx_avail_index;
  io_fence();
  *rx_notify = QUEUE_RX;
}

static int console_open(void) {
  uint64_t features;
  int err = virtio_open(&device);
  if (err != SYS_OK) {
    return err;
  }
  err = virtio_negotiate(&device, VIRTIO_F_VERSION_1 | VIRTIO_F_ACCESS_PLATFORM,
                         VIRTIO_F_ORDER_PLATFORM, &features);
  if (err != SYS_OK) {
    return err;
  }

  rx_size = virtio_queue_max_size(&device, QUEUE_RX);
  tx_size = virtio_queue_max_size(&device, QUEUE_TX);
  if (rx_size == 0 || tx_size == 0) {
    return SYS_ERR_UNSUPPORTED;
  }
  if (rx_size > QUEUE_SIZE) {
    rx_size = QUEUE_SIZE;
  }
  if (tx_size > QUEUE_SIZE) {
    tx_size = QUEUE_SIZE;
  }

  err = map_queues();
  if (err == SYS_OK) {
    err = virtio_queue_enable(
        &device, QUEUE_RX, rx_size,
        driver_address + offsetof(struct driver_page, rx_desc),
        driver_address + offsetof(struct driver_page, rx_avail),
        device_address + offsetof(struct device_page, rx_used), &rx_notify);
  }
  if (err == SYS_OK) {
    err = virtio_queue_enable(
        &device, QUEUE_TX, tx_size,
        driver_address + offsetof(struct driver_page, tx_desc),
        driver_address + offsetof(struct driver_page, tx_avail),
        device_address + offsetof(struct device_page, tx_used), &tx_notify);
  }
  if (err != SYS_OK) {
    return err;
  }

  virtio_start(&device);
  for (uint16_t i = 0; i < rx_size; ++i) {
    post_rx(i);
  }
  return SYS_OK;
}

static void console_close(void) {
  virtio_reset(&device);
}

static void accept_client(void) {
  while (client == CAP_SLOT_NULL && !control_closed) {
    size_t size;
    size_t cap_count;
    int err = sys_channel_read(PCI_DRIVER_SLOT_CLIENT, NULL, 0, &size, &client,
                               1, &cap_count);
    if (err == SYS_ERR_WOULD_BLOCK) {
      return;
    }
    if (err != SYS_OK) {
      control_closed = true;
    } else if (cap_count == 1) {
      client_closed = false;
      err = sys_channel_bind(
          client, SIGNAL_READABLE | SIGNAL_WRITABLE | SIGNAL_PEER_CLOSED, wake,
          WAKE_CLIENT);
      if (err != SYS_OK) {
        sys_cap_delete(client);
        client = CAP_SLOT_NULL;
      }
    }
  }
}

static void drain_rx(void) {
  while (device_page->rx_used.index != rx_used_index) {
    io_fence();
    uint32_t elem = rx_used_index % rx_size;
    uint32_t id = device_page->rx_used.ring[elem].id;
    uint32_t len = device_page->rx_used.ring[elem].length;
    ++rx_used_index;
    if (id >= rx_size) {
      continue;
    }
    if (len > RX_CHUNK) {
      len = RX_CHUNK;
    }
    for (uint32_t i = 0; i < len; ++i) {
      if (input_count < INPUT_SIZE) {
        input[(input_first + input_count) % INPUT_SIZE] =
            device_page->rx_data[id][i];
        ++input_count;
      }
    }
    post_rx((uint16_t)id);
  }
}

static void drain_tx(void) {
  while (device_page->tx_used.index != tx_used_index) {
    io_fence();
    ++tx_used_index;
    tx_in_flight = false;
  }
}

static bool pass_on_input(void) {
  while (input_count != 0 && client != CAP_SLOT_NULL && !client_closed) {
    size_t length = INPUT_SIZE - input_first;
    length = length < input_count ? length : input_count;
    length = length < SERIAL_MAX_INPUT ? length : SERIAL_MAX_INPUT;
    int err = sys_channel_write(client, &input[input_first], length, NULL, 0);
    if (err == SYS_ERR_WOULD_BLOCK) {
      return false;
    }
    if (err == SYS_ERR_NO_MEM) {
      return true;
    }
    if (err != SYS_OK) {
      client_closed = true;
      return false;
    }
    input_first = (input_first + length) % INPUT_SIZE;
    input_count -= length;
  }
  return false;
}

static bool accept_output(void) {
  if (client == CAP_SLOT_NULL) {
    return false;
  }
  uint32_t caps[CHANNEL_MAX_MESSAGE_CAPS];
  size_t cap_count = 0;
  output_sent = 0;
  output_size = 0;
  int err = sys_channel_read(client, output, sizeof(output), &output_size, caps,
                             CHANNEL_MAX_MESSAGE_CAPS, &cap_count);
  if (err != SYS_OK) {
    output_size = 0;
    if (err == SYS_ERR_WOULD_BLOCK) {
      return false;
    }
    sys_cap_delete(client);
    client = CAP_SLOT_NULL;
    return true;
  }
  for (size_t i = 0; i < cap_count; ++i) {
    sys_cap_delete(caps[i]);
  }
  return true;
}

static void transmit(void) {
  if (tx_in_flight) {
    return;
  }
  while (output_sent == output_size) {
    if (!accept_output()) {
      return;
    }
  }
  size_t chunk = output_size - output_sent;
  if (chunk > TX_CHUNK) {
    chunk = TX_CHUNK;
  }
  for (size_t i = 0; i < chunk; ++i) {
    driver_page->tx_data[i] = output[output_sent + i];
  }
  output_sent += chunk;

  driver_page->tx_desc[0].address =
      driver_address + offsetof(struct driver_page, tx_data);
  driver_page->tx_desc[0].length = (uint32_t)chunk;
  driver_page->tx_desc[0].flags = 0;
  driver_page->tx_desc[0].next = 0;

  driver_page->tx_avail.ring[tx_avail_index % tx_size] = 0;
  io_fence();
  driver_page->tx_avail.index = ++tx_avail_index;
  io_fence();
  *tx_notify = QUEUE_TX;
  tx_in_flight = true;
}

static bool transfer(void) {
  accept_client();
  drain_rx();
  drain_tx();
  bool retry = pass_on_input();
  transmit();
  return retry;
}

static int serve(void) {
  int err = sys_irq_bind(PCI_DRIVER_SLOT_IRQ, wake, WAKE_INTERRUPT);
  if (err == SYS_OK) {
    err = sys_irq_ack(PCI_DRIVER_SLOT_IRQ);
  }
  if (err == SYS_OK) {
    err = sys_channel_bind(PCI_DRIVER_SLOT_CLIENT,
                           SIGNAL_READABLE | SIGNAL_PEER_CLOSED, wake,
                           WAKE_CONTROL);
  }
  bool retry = err == SYS_OK && transfer();
  while (err == SYS_OK && !(control_closed && client == CAP_SLOT_NULL &&
                            output_sent == output_size && !tx_in_flight)) {
    uint64_t bits = 0;
    err =
        sys_notification_wait(wake, retry ? RETRY_NS : TIMEOUT_FOREVER, &bits);
    if (err == SYS_ERR_TIMED_OUT) {
      err = SYS_OK;
      bits = 0;
    }
    if (bits & WAKE_INTERRUPT) {
      uint8_t isr = *device.isr;
      io_fence();
      (void)isr;
      retry = transfer();
      sys_irq_ack(PCI_DRIVER_SLOT_IRQ);
    } else {
      retry = transfer();
    }
  }
  return err;
}

int main(void) {
  int err = sys_notification_create(CAP_SLOT_ANY, &wake);
  if (err == SYS_OK) {
    err = console_open();
  }
  if (err == SYS_OK) {
    log_line("virtioconsoled: ready");
    err = serve();
    console_close();
  } else if (err == SYS_ERR_UNSUPPORTED) {
    log_line("virtioconsoled: device is not supported, or would bypass the IOMMU");
  }
  if (err != SYS_OK) {
    log_line("virtioconsoled: stopped (error -%u)", (unsigned)-err);
  }
  sys_cap_delete(PCI_DRIVER_SLOT_CLIENT);
  return err != SYS_OK;
}
