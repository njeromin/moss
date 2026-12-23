#pragma once

// Exercise interrupt capabilities, with real interrupts if QEMU's edu device is
// at PCI address 00:02.0. Run before pcid, which expects to own the PCI bus.
// Skips machines without an interrupt controller. Returns zero or the failing
// step.
int irq_test(const void* dtb);
