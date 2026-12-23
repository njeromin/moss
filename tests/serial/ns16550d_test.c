/* Run the serial port driver against a model of a 16550, which unlike QEMU's takes
 time to send and receives while the driver is running. Run from the repository
 root:
 cc -std=gnu11 -g -O1 -Wall -Wextra -Werror \
 -fsanitize=undefined -fsanitize-undefined-trap-on-error \
 -Itests/serial/include -Icommon/include -Iuserspace/libserial/include \
 -Iuserspace/services/ns16550d -idirafter userspace/libc/include \
 tests/serial/ns16550d_test.c -o /tmp/ns16550d_test && /tmp/ns16550d_test
 */
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define main driver_main
#include "../../userspace/services/ns16550d/main.c"
#undef main
#include "../../userspace/services/ns16550d/uart.c"

#define TOTAL 60000
#define FIFO 16
#define QUEUE 4
#define PAGE_OFFSET 0x100

static struct serial_setup setup_message;
static uint8_t register_pages[8192];

// The machine. Its interrupt controller either only notices when the port starts to
// interrupt, or also repeats an interrupt which is still active.
static bool repeats;
static bool latched;
static bool masked;
static bool was_active;

// The port.
static uint8_t enable_register;
static uint8_t receive_fifo[FIFO];
static size_t receive_count;
static size_t transmit_count;
static uint8_t transmit_fifo[FIFO];
static bool empty_pending;

// What is typed, and what has left the port.
static size_t typed;
static size_t delivered;
static size_t sent;
static size_t requested;
static size_t output_total;
static bool client_stuck;
// Until the driver cannot take any more input.
static bool client_very_stuck;
static unsigned times_full;
static bool client_gone;

// Channel to the driver, with messages of varying sizes.
static size_t queued_sizes[QUEUE];
static size_t queued;
static uint64_t signals;
static unsigned out_of_memory;
static unsigned accesses;

static uint8_t pattern(size_t index) {
  return (uint8_t)(index * 7 + index / 251);
}

static bool port_active(void) {
  return ((enable_register & 1) && receive_count != 0) ||
         ((enable_register & 2) && empty_pending);
}

static void update_line(void) {
  bool active = port_active();
  if (active && (!was_active || repeats) && !masked) {
    latched = true;
  }
  was_active = active;
}

// Like QEMU's, remember an interrupt which starts while the last is handled.
static void note_edge(void) {
  bool active = port_active();
  if (active && !was_active) {
    latched = true;
  }
  update_line();
}

static void pass_time(void) {
  if (transmit_count != 0 && rand() % 4 == 0) {
    assert(transmit_fifo[0] == pattern(sent));
    ++sent;
    memmove(transmit_fifo, transmit_fifo + 1, --transmit_count);
    if (transmit_count == 0) {
      empty_pending = true;
    }
  }
  // Whoever is typing stops while the port is full, as QEMU does.
  // Input which nobody wants must not keep the rest of the output from being sent.
  size_t limit = client_gone ? TOTAL + 500 : TOTAL;
  if (typed < limit && receive_count < FIFO && rand() % 3 == 0) {
    receive_fifo[receive_count++] = pattern(typed++);
  }
  note_edge();
}

static size_t reg_of(const volatile void* address, unsigned access_width) {
  size_t offset = (size_t)((const volatile uint8_t*)address - register_pages);
  assert(access_width == setup_message.register_width && offset >= PAGE_OFFSET);
  offset -= PAGE_OFFSET;
  assert(offset % ((size_t)1 << setup_message.register_shift) == 0);
  offset >>= setup_message.register_shift;
  assert(offset < 8);
  // Making no progress for this long means that the driver is stuck in a loop.
  assert(++accesses < 100000);
  return offset;
}

static uint8_t model_read(size_t reg) {
  pass_time();
  uint8_t value = 0;
  switch (reg) {
    case 0:
      assert(receive_count != 0);
      value = receive_fifo[0];
      memmove(receive_fifo, receive_fifo + 1, --receive_count);
      break;
    case 2:
      value = 0xc1;
      if ((enable_register & 1) && receive_count != 0) {
        value = 0xc4;
      } else if ((enable_register & 2) && empty_pending) {
        value = 0xc2;
        empty_pending = false;
      }
      break;
    case 5:
      value = (uint8_t)((receive_count != 0 ? 1 : 0) |
                        (transmit_count == 0 ? 0x20 : 0));
      break;
    default:
      break;
  }
  note_edge();
  return value;
}

static void model_write(size_t reg, uint8_t value) {
  if (reg == 0) {
    assert(transmit_count < FIFO);
    transmit_fifo[transmit_count++] = value;
    empty_pending = false;
  } else if (reg == 1) {
    if ((value & 2) && !(enable_register & 2) && transmit_count == 0) {
      empty_pending = true;
    }
    enable_register = value;
  }
  note_edge();
  pass_time();
}

uint8_t io_read8(const volatile void* address) {
  return model_read(reg_of(address, 1));
}

uint32_t io_read32(const volatile void* address) {
  return model_read(reg_of(address, 4));
}

void io_write8(volatile void* address, uint8_t value) {
  model_write(reg_of(address, 1), value);
}

void io_write32(volatile void* address, uint32_t value) {
  model_write(reg_of(address, 4), (uint8_t)value);
}

int vm_map(uint32_t slot, size_t offset, size_t size, uint32_t access,
           void** address) {
  assert(slot == SERIAL_DRIVER_SLOT_REGISTERS && offset == 0 &&
         size == MAP_TO_END && access == (PROT_READ | PROT_WRITE));
  *address = register_pages;
  return SYS_OK;
}

int sys_memory_range_info(uint32_t slot, uint32_t field, size_t* value) {
  assert(slot == SERIAL_DRIVER_SLOT_REGISTERS && field == MEMORY_RANGE_SIZE);
  *value = sizeof(register_pages);
  return SYS_OK;
}

int sys_cap_delete(uint32_t slot) {
  assert(slot == SERIAL_DRIVER_SLOT_SETUP);
  return SYS_OK;
}

int sys_channel_write(uint32_t slot, const void* data, size_t size,
                      const uint32_t* caps, size_t cap_count) {
  assert(slot == SERIAL_DRIVER_SLOT_CLIENT && caps == NULL && cap_count == 0);
  assert(size != 0 && size <= SERIAL_MAX_INPUT);
  if (client_gone) {
    return SYS_ERR_PEER_CLOSED;
  }
  // Often at the end, when nothing else wakes the driver.
  if (rand() % (typed == TOTAL ? 2 : 50) == 0) {
    ++out_of_memory;
    return SYS_ERR_NO_MEM;
  }
  if (client_stuck || rand() % 20 == 0) {
    client_stuck = true;
    client_very_stuck = client_very_stuck || rand() % 100 == 0;
    return SYS_ERR_WOULD_BLOCK;
  }
  for (size_t i = 0; i < size; ++i) {
    assert(((const uint8_t*)data)[i] == pattern(delivered++));
  }
  accesses = 0;
  return SYS_OK;
}

int sys_channel_read(uint32_t slot, void* data, size_t max_size, size_t* size,
                     uint32_t* caps, size_t max_caps, size_t* cap_count) {
  (void)caps;
  (void)max_caps;
  *cap_count = 0;
  if (slot == SERIAL_DRIVER_SLOT_SETUP) {
    assert(max_size == sizeof(setup_message));
    memcpy(data, &setup_message, sizeof(setup_message));
    *size = sizeof(setup_message);
    return SYS_OK;
  }
  if (queued == 0) {
    return client_gone ? SYS_ERR_PEER_CLOSED : SYS_ERR_WOULD_BLOCK;
  }
  *size = queued_sizes[0];
  memmove(queued_sizes, queued_sizes + 1, --queued * sizeof(queued_sizes[0]));
  assert(*size <= max_size);
  for (size_t i = 0; i < *size; ++i) {
    ((uint8_t*)data)[i] = pattern(requested + i);
  }
  requested += *size;
  accesses = 0;
  return SYS_OK;
}

int sys_channel_bind(uint32_t slot, uint32_t wanted, uint32_t notification,
                     uint64_t bits) {
  assert(slot == SERIAL_DRIVER_SLOT_CLIENT && notification == 99);
  assert(wanted == (SIGNAL_READABLE | SIGNAL_WRITABLE | SIGNAL_PEER_CLOSED));
  assert(bits == WAKE_CLIENT);
  return SYS_OK;
}

int sys_notification_create(uint32_t slot, uint32_t* out) {
  assert(slot == CAP_SLOT_ANY);
  *out = 99;
  return SYS_OK;
}

int sys_irq_bind(uint32_t slot, uint32_t notification, uint64_t bits) {
  assert(slot == SERIAL_DRIVER_SLOT_IRQ && notification == 99);
  assert(bits == WAKE_INTERRUPT);
  masked = true;
  return SYS_OK;
}

int sys_irq_ack(uint32_t slot) {
  assert(slot == SERIAL_DRIVER_SLOT_IRQ);
  masked = false;
  if (repeats && port_active()) {
    latched = true;
  }
  return SYS_OK;
}

static size_t queued_total(void) {
  size_t total = 0;
  for (size_t i = 0; i < queued; ++i) {
    total += queued_sizes[i];
  }
  return total;
}

static void run_client(void) {
  if (client_very_stuck && (typed == TOTAL || (input_count == INPUT_SIZE &&
                                               receive_count == FIFO))) {
    client_very_stuck = false;
    times_full += input_count == INPUT_SIZE;
  }
  if (client_stuck && !client_very_stuck && rand() % 4 == 0) {
    client_stuck = false;
    signals |= WAKE_CLIENT;
  }
  size_t total = requested + queued_total();
  if (queued < QUEUE && total < output_total && rand() % 40 == 0) {
    size_t size = (size_t)rand() % (rand() % 4 == 0 ? 4096 : 40) + 1;
    queued_sizes[queued++] =
        size < output_total - total ? size : output_total - total;
    signals |= WAKE_CLIENT;
  }
  if (!client_gone && total == output_total && delivered == TOTAL) {
    client_gone = true;
    signals |= WAKE_CLIENT;
  }
}

int sys_notification_wait(uint32_t slot, uint64_t timeout_ns, uint64_t* bits) {
  assert(slot == 99);
  accesses = 0;
  // Nothing is lost if this goes on forever, unless something could have happened.
  for (unsigned i = 0; i < 200000; ++i) {
    if (latched && !masked) {
      latched = false;
      masked = true;
      signals |= WAKE_INTERRUPT;
    }
    if (signals != 0) {
      *bits = signals;
      signals = 0;
      return SYS_OK;
    }
    if (timeout_ns != TIMEOUT_FOREVER && i == 50) {
      return SYS_ERR_TIMED_OUT;
    }
    pass_time();
    run_client();
  }
  printf("stuck: typed %zu delivered %zu requested %zu sent %zu\n", typed,
         delivered, requested, sent);
  abort();
}

void log_line(const char* format, ...) {
  (void)format;
}

static void reset(void) {
  latched = masked = was_active = empty_pending = false;
  enable_register = 0;
  receive_count = transmit_count = 0;
  typed = delivered = sent = requested = 0;
  client_stuck = client_very_stuck = client_gone = false;
  queued = 0;
  signals = 0;
  input_first = input_count = output_sent = output_size = 0;
  closed = false;
  enabled = 0;
}

int main(void) {
  for (unsigned round = 0; round < 24; ++round) {
    srand(round);
    reset();
    repeats = round % 2 == 0;
    // With little output, only input keeps the driver going.
    output_total = round % 4 < 2 ? 100 : TOTAL;
    setup_message =
        (struct serial_setup){.offset = PAGE_OFFSET, .register_width = 1};
    if (round % 3 == 1) {
      setup_message.register_shift = 2;
      setup_message.register_width = 4;
    }
    assert(driver_main() == 0);
    assert(delivered == TOTAL && requested == output_total);
    // The last bytes leave after the driver has stopped.
    while (transmit_count != 0) {
      pass_time();
    }
    assert(sent == output_total && enable_register == 0);
  }
  assert(out_of_memory != 0 && times_full != 0);
  // Registers must fit, and be aligned.
  const struct serial_setup invalid[] = {
      {.offset = 8190, .register_width = 1},
      {.offset = 0, .register_width = 2},
      {.offset = 2, .register_shift = 2, .register_width = 4},
      {.offset = 0, .register_shift = 0, .register_width = 4},
      {.offset = 0, .register_shift = 31, .register_width = 1},
      {.offset = 9000, .register_width = 1},
  };
  for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
    assert(uart_open(&invalid[i]) == SYS_ERR_UNSUPPORTED);
  }
  puts("ns16550d tests passed");
  return 0;
}
