#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <serial/driver.h>

// Registers of the serial port. The speed and format stay as firmware set them.

// Map the registers, and start with interrupts off. Returns a syscall error code.
int uart_open(const struct serial_setup* setup);
void uart_close(void);

// Whether the port still has a reason to interrupt. Clears the one for being ready
// for output.
bool uart_interrupting(void);
// Choose what to interrupt for.
void uart_enable(bool input, bool output);

bool uart_get(uint8_t* byte);
// Send as many bytes as there is room for, and return how many.
size_t uart_put(const uint8_t* data, size_t size);
