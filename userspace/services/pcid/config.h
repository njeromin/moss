#pragma once

#include <stddef.h>
#include <stdint.h>

// Access to PCI configuration space, which main.c maps at startup.

extern volatile uint8_t* config_space;

#define BUS_SHIFT 20
#define DEVICE_SHIFT 15
#define FUNCTION_SHIFT 12

// Registers are read and written 32 bits at a time.
#define REG_ID 0x00
#define REG_COMMAND 0x04
#define REG_CLASS 0x08
#define REG_HEADER 0x0c
#define REG_BAR0 0x10
#define REG_INTERRUPT 0x3c

#define COMMAND_IO (1u << 0)
#define COMMAND_MEMORY (1u << 1)
#define COMMAND_BUS_MASTER (1u << 2)
#define COMMAND_NO_INTERRUPT (1u << 10)
// The upper half of REG_COMMAND holds write-one-to-clear status bits.
#define COMMAND_MASK 0xffffu

// 1 for INTA to 4 for INTD, or zero if the function has no wired interrupt.
#define INTERRUPT_PIN(interrupt) (((interrupt) >> 8) & 0xff)

#define HEADER_TYPE(header) (((header) >> 16) & 0x7f)
#define HEADER_TYPE_DEVICE 0
#define HEADER_MULTI_FUNCTION (1u << 23)

struct pci_function {
  unsigned bus;
  unsigned device;
  unsigned function;
};

// Where the registers of a function start.
static inline size_t config_offset(struct pci_function at) {
  return ((size_t)at.bus << BUS_SHIFT) + ((size_t)at.device << DEVICE_SHIFT) +
         ((size_t)at.function << FUNCTION_SHIFT);
}

static inline volatile uint32_t* config_register(struct pci_function at,
                                                 unsigned reg) {
  return (volatile uint32_t*)(config_space + config_offset(at) + reg);
}

static inline uint32_t config_read(struct pci_function at, unsigned reg) {
  return *config_register(at, reg);
}

static inline void config_write(struct pci_function at, unsigned reg,
                                uint32_t value) {
  *config_register(at, reg) = value;
}
