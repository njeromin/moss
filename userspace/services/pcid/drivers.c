#include "drivers.h"

#include <log.h>
#include <syscall.h>
#include <pci/devices.h>

static uint32_t requester_id(struct pci_function at) {
  return (at.bus << 8) | (at.device << 3) | at.function;
}

static void delete_caps(const uint32_t* caps, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    sys_cap_delete(caps[i]);
  }
}

static int slice_device_caps(struct pci_function at,
                             const struct bar_windows* windows,
                             const struct bars* bars, uint32_t interrupt_line,
                             uint32_t caps[CHANNEL_MAX_MESSAGE_CAPS],
                             size_t* cap_count, uint8_t* bar_mask) {
  size_t count = 0;
  uint8_t mask = 0;
  int err = sys_irq_create(CAP_SLOT_IRQ_LINES, interrupt_line, IRQ_SHARED,
                           CAP_SLOT_ANY, &caps[count]);
  if (err != SYS_OK) {
    return err;
  }
  ++count;

  uint32_t config_rw;
  err = sys_memory_range_slice(CAP_SLOT_PCI_CONFIG, config_offset(at),
                               FRAME_SIZE, CAP_SLOT_ANY, &config_rw);
  if (err == SYS_OK) {
    err = sys_cap_copy(config_rw, CAP_SLOT_CNODE, CAP_SLOT_ANY,
                       CAP_RIGHT_READ | CAP_RIGHT_GRANT, &caps[count]);
    sys_cap_delete(config_rw);
  }
  if (err != SYS_OK) {
    delete_caps(caps, count);
    return err;
  }
  ++count;

  for (uint32_t i = 0; i < BAR_COUNT; ++i) {
    if (bars->size[i] == 0) {
      continue;
    }
    const struct bar_window* window =
        bars->high[i] ? &windows->mem64 : &windows->mem32;
    size_t size = bars->size[i] > FRAME_SIZE ? bars->size[i] : FRAME_SIZE;
    err = sys_memory_range_slice(window->slot,
                                 bars->address[i] - window->start, size,
                                 CAP_SLOT_ANY, &caps[count]);
    if (err != SYS_OK) {
      delete_caps(caps, count);
      return err;
    }
    mask |= (uint8_t)(1u << i);
    ++count;
  }

  *cap_count = count;
  *bar_mask = mask;
  return SYS_OK;
}

void device_announce(struct pci_function at, uint32_t pci_id,
                     const struct bar_windows* windows, const struct bars* bars,
                     uint32_t interrupt_line) {
  uint32_t command = config_read(at, REG_COMMAND) & COMMAND_MASK;
  uint32_t caps[CHANNEL_MAX_MESSAGE_CAPS];
  size_t cap_count = 0;
  uint8_t bar_mask = 0;
  int err = slice_device_caps(at, windows, bars, interrupt_line, caps,
                              &cap_count, &bar_mask);
  if (err != SYS_OK) {
    log_line("pcid: cannot prepare %02x:%02x.%u (error -%u)", at.bus, at.device,
             at.function, (unsigned)-err);
    return;
  }

  struct pci_device_request request = {
      .pci_id = pci_id,
      .requester_id = requester_id(at),
      .bar_mask = bar_mask,
  };
  struct pci_device_reply reply;
  struct channel_call call = {
      .request = &request,
      .request_size = sizeof(request),
      .request_caps = caps,
      .request_cap_count = cap_count,
      .reply = &reply,
      .reply_capacity = sizeof(reply),
  };
  size_t reply_size = 0;
  size_t reply_caps = 0;
  err = sys_channel_call(PCID_SLOT_DEVICES, &call, TIMEOUT_FOREVER, &reply_size,
                         &reply_caps);
  if (err == SYS_OK && reply_size == sizeof(reply) && reply.status == SYS_OK) {
    // The caller has created the DMA context and confined the device.
    config_write(at, REG_COMMAND,
                 (command | COMMAND_BUS_MASTER) & ~COMMAND_NO_INTERRUPT);
    return;
  }

  config_write(at, REG_COMMAND, command);
  if (err != SYS_OK) {
    log_line("pcid: cannot report %02x:%02x.%u (error -%u)", at.bus, at.device,
             at.function, (unsigned)-err);
  }
}
