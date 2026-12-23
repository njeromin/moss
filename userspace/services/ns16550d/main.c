#include <log.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <syscall.h>
#include <serial/client.h>
#include <serial/driver.h>
#include "uart.h"

// Driver for serial ports compatible with the National Semiconductor 16550.

#define WAKE_INTERRUPT 0x1
#define WAKE_CLIENT 0x2
#define WAKE_CONTROL 0x4

#define INPUT_SIZE 4096
// How long to wait before passing on input again after running out of memory.
#define RETRY_NS 10000000ULL

// Input which the client has no room for yet. Once this is full, the rest waits in
// the port, which drops what does not fit there.
static uint8_t input[INPUT_SIZE];
static size_t input_first;
static size_t input_count;

// The message being sent. The next one waits in the channel until it is done.
static uint8_t output[CHANNEL_MAX_MESSAGE_BYTES];
static size_t output_sent;
static size_t output_size;

static uint32_t wake;

static uint32_t client = CAP_SLOT_NULL;
// The client takes no more input, but may have left output to send.
static bool client_closed;
// There will not be any more clients.
static bool control_closed;

// Get the next client if there is none.
static void accept_client(void) {
  while (client == CAP_SLOT_NULL && !control_closed) {
    size_t size;
    size_t cap_count;
    int err = sys_channel_read(SERIAL_DRIVER_SLOT_CONTROL, NULL, 0, &size,
                               &client, 1, &cap_count);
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

static void receive(void) {
  uint8_t byte;
  while (input_count < INPUT_SIZE && uart_get(&byte)) {
    input[(input_first + input_count) % INPUT_SIZE] = byte;
    ++input_count;
  }
}

// Returns whether to try again after a delay.
static bool pass_on_input(void) {
  while (input_count != 0 && client != CAP_SLOT_NULL && !client_closed) {
    size_t length = INPUT_SIZE - input_first;
    length = length < input_count ? length : input_count;
    length = length < SERIAL_MAX_INPUT ? length : SERIAL_MAX_INPUT;
    int err = sys_channel_write(client, &input[input_first], length, NULL, 0);
    if (err == SYS_ERR_WOULD_BLOCK) {
      return false;  // The channel says when there is room.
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

// Get the next message to send, or let go of a client which has closed its channel.
// Returns false if there is nothing to do.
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

// Send at most one message. Returns whether there may be another to send now.
static bool transmit(void) {
  if (output_sent == output_size && !accept_output()) {
    return false;
  }
  while (output_sent != output_size) {
    size_t sent = uart_put(output + output_sent, output_size - output_sent);
    output_sent += sent;
    if (sent == 0) {
      return false;  // The port interrupts when it has room.
    }
  }
  return true;
}

static bool transfer(void) {
  bool retry;
  do {
    accept_client();
    // Before each message, as a busy client may never run out of them.
    receive();
    retry = pass_on_input();
  } while (transmit());
  uart_enable(input_count < INPUT_SIZE, output_sent != output_size);
  return retry;
}

static int serve(void) {
  int err = sys_irq_bind(SERIAL_DRIVER_SLOT_IRQ, wake, WAKE_INTERRUPT);
  if (err == SYS_OK) {
    err = sys_irq_ack(SERIAL_DRIVER_SLOT_IRQ);
  }
  if (err == SYS_OK) {
    err = sys_channel_bind(SERIAL_DRIVER_SLOT_CONTROL,
                           SIGNAL_READABLE | SIGNAL_PEER_CLOSED, wake,
                           WAKE_CONTROL);
  }
  bool retry = err == SYS_OK && transfer();
  // This is only noticed after everything from the last client has been sent.
  while (err == SYS_OK && !control_closed) {
    uint64_t bits = 0;
    err =
        sys_notification_wait(wake, retry ? RETRY_NS : TIMEOUT_FOREVER, &bits);
    if (err == SYS_ERR_TIMED_OUT) {
      err = SYS_OK;
      bits = 0;
    }
    retry = transfer();
    if (bits & WAKE_INTERRUPT) {
      // Not every interrupt controller repeats an interrupt which is still active,
      // so there must be no reason left for one before allowing the next.
      while (uart_interrupting()) {
        retry = transfer();
      }
      sys_irq_ack(SERIAL_DRIVER_SLOT_IRQ);
    }
  }
  return err;
}

static int read_setup(struct serial_setup* setup) {
  size_t size;
  size_t cap_count;
  int err = sys_channel_read(SERIAL_DRIVER_SLOT_CONTROL, setup, sizeof(*setup),
                             &size, NULL, 0, &cap_count);
  return err == SYS_OK && size != sizeof(*setup) ? SYS_ERR_INVALID_ARG : err;
}

int main(void) {
  struct serial_setup setup;
  int err = read_setup(&setup);
  if (err == SYS_OK) {
    err = sys_notification_create(CAP_SLOT_ANY, &wake);
  }
  if (err == SYS_OK) {
    err = uart_open(&setup);
  }
  if (err == SYS_OK) {
    err = serve();
    uart_close();
  }
  if (err != SYS_OK) {
    log_line("ns16550d: stopped (error -%u)", (unsigned)-err);
  }
  return err != SYS_OK;
}
