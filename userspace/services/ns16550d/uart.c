#include "uart.h"

#include <io.h>
#include <syscall.h>
#include <vm.h>

#define REG_DATA 0
#define REG_INTERRUPT_ENABLE 1
#define REG_INTERRUPT_ID 2  // When reading.
#define REG_FIFO_CONTROL 2  // When writing.
#define REG_MODEM_CONTROL 4
#define REG_LINE_STATUS 5
#define REG_COUNT 8

#define ENABLE_INPUT 0x01
#define ENABLE_OUTPUT 0x02
#define ID_NONE 0x01
#define ID_FIFOS 0xc0
#define FIFO_ENABLE 0x01
// PCs only connect the interrupt with this set. Others ignore it.
#define MODEM_OUT2 0x08
#define STATUS_INPUT 0x01
#define STATUS_OUTPUT_EMPTY 0x20

#define FIFO_SIZE 16

static volatile uint8_t* regs;
static uint32_t shift;
static uint32_t width;
static size_t output_room;
static uint8_t enabled;

static uint8_t read_reg(unsigned reg) {
  volatile uint8_t* address = regs + ((size_t)reg << shift);
  uint8_t value = width == 4 ? (uint8_t)io_read32(address) : io_read8(address);
  io_fence();
  return value;
}

static void write_reg(unsigned reg, uint8_t value) {
  volatile uint8_t* address = regs + ((size_t)reg << shift);
  io_fence();
  if (width == 4) {
    io_write32(address, value);
  } else {
    io_write8(address, value);
  }
}

int uart_open(const struct serial_setup* setup) {
  size_t size;
  int err = sys_memory_range_info(SERIAL_DRIVER_SLOT_REGISTERS,
                                  MEMORY_RANGE_SIZE, &size);
  if (err != SYS_OK) {
    return err;
  }
  if ((setup->register_width != 1 && setup->register_width != 4) ||
      setup->register_shift > 4 ||
      (setup->register_width == 4 && setup->register_shift < 2) ||
      setup->offset % setup->register_width != 0 || setup->offset > size ||
      size - setup->offset < (size_t)REG_COUNT << setup->register_shift) {
    return SYS_ERR_UNSUPPORTED;
  }
  void* pages;
  err = vm_map(SERIAL_DRIVER_SLOT_REGISTERS, 0, MAP_TO_END,
               PROT_READ | PROT_WRITE, &pages);
  if (err != SYS_OK) {
    return err;
  }
  regs = (volatile uint8_t*)pages + setup->offset;
  shift = setup->register_shift;
  width = setup->register_width;
  uart_enable(false, false);
  write_reg(REG_FIFO_CONTROL, FIFO_ENABLE);
  output_room =
      (read_reg(REG_INTERRUPT_ID) & ID_FIFOS) == ID_FIFOS ? FIFO_SIZE : 1;
  write_reg(REG_MODEM_CONTROL, read_reg(REG_MODEM_CONTROL) | MODEM_OUT2);
  return SYS_OK;
}

void uart_close(void) {
  uart_enable(false, false);
}

bool uart_interrupting(void) {
  return (read_reg(REG_INTERRUPT_ID) & ID_NONE) == 0;
}

void uart_enable(bool input, bool output) {
  uint8_t enable =
      (uint8_t)((input ? ENABLE_INPUT : 0) | (output ? ENABLE_OUTPUT : 0));
  if (enable != enabled || enable == 0) {
    enabled = enable;
    write_reg(REG_INTERRUPT_ENABLE, enable);
  }
}

bool uart_get(uint8_t* byte) {
  if ((read_reg(REG_LINE_STATUS) & STATUS_INPUT) == 0) {
    return false;
  }
  *byte = read_reg(REG_DATA);
  return true;
}

size_t uart_put(const uint8_t* data, size_t size) {
  if ((read_reg(REG_LINE_STATUS) & STATUS_OUTPUT_EMPTY) == 0) {
    return 0;
  }
  size_t count = size < output_room ? size : output_room;
  for (size_t i = 0; i < count; ++i) {
    write_reg(REG_DATA, data[i]);
  }
  return count;
}
