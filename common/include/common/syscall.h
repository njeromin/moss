#pragma once

#include <stddef.h>
#include <stdint.h>

// Core Lifecycle Syscalls
#define SYSCALL_YIELD 0x00
// End the calling task, and the process if it was the last one.
#define SYSCALL_EXIT 0x01
// End the process, with all of its tasks.
#define SYSCALL_PROCESS_EXIT 0x04
// Print one line of at most DEBUG_LOG_MAX_BYTES to the kernel console.
#define SYSCALL_DEBUG_LOG 0x02
#define DEBUG_LOG_MAX_BYTES 256
#define SYSCALL_CPU_INFO 0x03
// SYSCALL_CPU_INFO fields. CPUs are numbered from zero.
#define CPU_INFO_COUNT 0
// Where the caller was running, which may have changed by the time it looks.
#define CPU_INFO_CURRENT 1
// Get the time since the machine started in nanoseconds, which is the same on all
// CPUs and never goes back.
#define SYSCALL_CLOCK_GET 0x05
// Get how often per second the counter behind that clock advances. On RISC-V, processes
// can read it with rdtime.
#define SYSCALL_CLOCK_FREQUENCY 0x06
// Power off or reboot the machine. Needs a power capability with CAP_RIGHT_WRITE.
// Does not return if it succeeds.
#define SYSCALL_SYSTEM_RESET 0x07
#define SYSTEM_RESET_SHUTDOWN 0
#define SYSTEM_RESET_REBOOT 1
#define SYSTEM_RESET_WARM_REBOOT 2

// Memory & Address Space Syscalls
// Create a process, which can use up to a limit of memory in bytes. It pays for what
// it allocates, however many processes share it, for the messages it sends, for its
// threads, and for keeping track of its mappings. Exceeding the limit fails with
// SYS_ERR_NO_MEM.
//
// All of it counts towards the limit of the process which created it too, as does
// the part which is reserved for it even if it does not use that. So it can always
// have what is reserved, while more may not be available.
#define SYSCALL_VSPACE_CREATE 0x10
// Leaves only the limit of the creator, and of those above it.
#define MEMORY_UNLIMITED SIZE_MAX
#define SYSCALL_VSPACE_DESTROY 0x11
#define SYSCALL_VSPACE_INFO 0x19
// SYSCALL_VSPACE_INFO fields. Memory is in bytes, and what is used includes what is
// counted for processes which it created.
#define VSPACE_MEMORY_USED 0
#define VSPACE_MEMORY_RESERVED 1
#define VSPACE_MEMORY_LIMIT 2
// Whether and how it has ended, one of the values below. This is known before
// anything it owns is released, such as its channels, and never changes again.
#define VSPACE_STATE 3
// What was passed to SYSCALL_PROCESS_EXIT, or by the last of its tasks to
// SYSCALL_EXIT, as an int. Zero unless the state is VSPACE_EXITED.
#define VSPACE_EXIT_STATUS 4
// How much more memory it can use now, given what others use. A process which can use
// all of that also takes it from its creator, whose reservation counts what both use.
#define VSPACE_MEMORY_AVAILABLE 5

#define VSPACE_ALIVE 0  // Or not started yet.
#define VSPACE_EXITED 1
#define VSPACE_CRASHED 2
#define VSPACE_DESTROYED 3
// Map part of a frame or memory range, given as an offset and size in whole
// pages. Returns the address, which the kernel picks if VADDR_ANY is given.
#define SYSCALL_VSPACE_MAP 0x12
#define VADDR_ANY UINTPTR_MAX
// A size which reaches from the offset to the end.
#define MAP_TO_END SIZE_MAX
// Must cover whole mappings, not parts of one.
#define SYSCALL_VSPACE_UNMAP 0x13
// Allocate zeroed memory. It is freed once no capability refers to it and it is
// not mapped in any process or for any device.
#define SYSCALL_FRAME_ALLOC 0x14
// Unit of frame allocation and of mapping addresses and sizes.
#define FRAME_SIZE 4096
#define SYSCALL_FRAME_INFO 0x15
// Create a capability for part of a frame, given in whole pages. All of the frame
// stays allocated for as long as any part of it is in use.
#define SYSCALL_FRAME_SLICE 0x18
// Query a memory range capability.
#define SYSCALL_MEMORY_RANGE_INFO 0x16
// Create a capability for a page-aligned part of a memory range.
#define SYSCALL_MEMORY_RANGE_SLICE 0x17
// Create a memory range for device registers, given by their physical address in
// whole pages. Fails with SYS_ERR_INVALID_ARG if any of it is RAM or cannot be
// addressed, and with SYS_ERR_BUSY if the kernel uses any of it.
#define SYSCALL_DEVICE_RANGE_CREATE 0x1a

// SYSCALL_MEMORY_RANGE_INFO fields
#define MEMORY_RANGE_SIZE 0
// Where the range starts within its first mapped page.
#define MEMORY_RANGE_PAGE_OFFSET 1
// Physical address, for device registers only.
#define MEMORY_RANGE_DEVICE_ADDRESS 2

// Task Management Syscalls
#define SYSCALL_TASK_CREATE 0x20
#define SYSCALL_TASK_CONFIGURE 0x21
#define SYSCALL_TASK_START 0x22
#define SYSCALL_TASK_SUSPEND 0x23
// Let a task run only on the CPUs in a struct cpu_set, or on all if the address is
// zero, which is the default. Others are ignored, but at least one must exist. The
// caller has moved when this returns. Another task which is running moves very
// soon. Other tasks can still run on these CPUs.
#define SYSCALL_TASK_SET_AFFINITY 0x24

// Inter-Process Communication Syscalls
#define SYSCALL_ENDPOINT_CREATE 0x30
#define SYSCALL_IPC_SEND 0x31
#define SYSCALL_IPC_RECV 0x32
#define SYSCALL_IPC_CALL 0x33
#define SYSCALL_IPC_REPLY 0x34
#define SYSCALL_CHANNEL_CREATE 0x30
#define SYSCALL_CHANNEL_WRITE 0x31
#define SYSCALL_CHANNEL_READ 0x32
// Send a request, given as a struct channel_call, and wait for the reply to it.
// Threads can share a channel for this, as each gets the reply to its own request.
//
// Messages must then start with an ID of 32 bits. The kernel chooses that of the
// request, with CHANNEL_CALL_ID set, and the reply must have the same one. Replies
// which come after the call has timed out are discarded. Requests sent in other
// ways can be mixed with calls if their IDs do not have CHANNEL_CALL_ID set.
//
// Fails with SYS_ERR_WOULD_BLOCK if the channel is full. The capabilities to send are
// given up even if this fails.
#define SYSCALL_CHANNEL_CALL 0x33
#define CHANNEL_CALL_ID 0x80000000u
#define SYSCALL_OBJECT_WAIT_ONE 0x34
// Set bits in a notification whenever a channel raises one of the given signals,
// or at once if one is already active. Replaces the endpoint's previous binding.
// CAP_SLOT_NULL as the notification only removes it.
#define SYSCALL_CHANNEL_BIND 0x35

#define CHANNEL_MAX_MESSAGE_BYTES 4096
#define CHANNEL_MAX_MESSAGE_CAPS 8

struct channel_call {
  const void* request;
  size_t request_size;
  const uint32_t* request_caps;
  size_t request_cap_count;
  // May be the same buffer as the request. A reply which does not fit is lost.
  void* reply;
  size_t reply_capacity;
  uint32_t* reply_caps;
  size_t reply_cap_capacity;
};

// Signals
#define SIGNAL_NONE 0u
#define SIGNAL_READABLE (1u << 0)
#define SIGNAL_WRITABLE (1u << 1)
#define SIGNAL_PEER_CLOSED (1u << 2)

// Capability Management Syscalls
#define SYSCALL_CNODE_CREATE 0x40
// Channels cannot be copied, since only one holder can receive each message. Ask
// whoever is at the other end for another channel instead.
#define SYSCALL_CAP_COPY 0x41
#define SYSCALL_CAP_DELETE 0x42
// Give a capability away, or move it to another slot. For a channel, this removes
// its binding and ends any waits and calls on it.
#define SYSCALL_CAP_MOVE 0x43

// DMA Syscalls
// Let a device read (PROT_READ) or write (PROT_WRITE) part of a frame, for which
// the frame capability needs the same rights. Creates a mapping capability, and the
// device loses access once every capability to the mapping is gone.
#define SYSCALL_DMA_MAP 0x50
// Get the address at which the device sees a mapping.
#define SYSCALL_DMA_MAPPING_INFO 0x51
// Create the DMA context of a PCI function, identified by its requester ID. Fails
// with SYS_ERR_UNSUPPORTED unless an IOMMU confines the device to memory mapped
// for it, and with SYS_ERR_BUSY if the function already has a context. The
// process given pays for the context and for the tables which translate addresses,
// so this should be the driver which is going to map memory in it.
#define SYSCALL_DMA_CONTEXT_CREATE 0x53

// Notification Syscalls
#define SYSCALL_NOTIFICATION_CREATE 0x60
#define SYSCALL_NOTIFICATION_SIGNAL 0x61
// Sleep until any bit is set, then return and clear them all.
#define SYSCALL_NOTIFICATION_WAIT 0x62

// Interrupt Syscalls. Lines are numbered as in the device tree.
// Create a capability for part of a range of lines.
#define SYSCALL_IRQ_RANGE_SLICE 0x70
// Take a line. Fails with SYS_ERR_BUSY if it is already taken, unless every
// owner uses IRQ_SHARED. Lasts until every capability to it is gone.
#define SYSCALL_IRQ_CREATE 0x71
#define IRQ_SHARED (1u << 0)
// Set bits in a notification when the interrupt fires, replacing any previous
// binding. CAP_SLOT_NULL as the notification only removes it.
#define SYSCALL_IRQ_BIND 0x72
// Let the interrupt fire. Needed once after binding it, and then after handling
// each interrupt. If the device is still interrupting, it fires again at once.
#define SYSCALL_IRQ_ACK 0x73

// Futex Syscalls. These let threads of one process sleep until a word of 32 bits in
// its memory changes. They go by address, so they do not work between processes, even
// for shared memory.
// Sleep until woken, if the word has the expected value. Fails with
// SYS_ERR_WOULD_BLOCK if it does not. Whoever changes the word first and then wakes
// its waiters does not miss any.
#define SYSCALL_FUTEX_WAIT 0x80
// Wake up to a number of threads, and get how many there were.
#define SYSCALL_FUTEX_WAKE 0x81
#define FUTEX_WAKE_ALL SIZE_MAX

// Timeouts are in nanoseconds. Zero never blocks.
#define TIMEOUT_FOREVER UINT64_MAX

// Syscall Error Codes
enum syscall_error {
  SYS_OK = 0,
  SYS_ERR_INVALID_ARG = -1,
  SYS_ERR_INVALID_CAP = -2,
  SYS_ERR_RIGHTS = -3,
  SYS_ERR_NO_MEM = -4,
  SYS_ERR_ALREADY_MAPPED = -5,
  SYS_ERR_NO_SLOT = -6,
  SYS_ERR_NOT_FOUND = -7,
  SYS_ERR_PEER_CLOSED = -8,
  SYS_ERR_WOULD_BLOCK = -9,
  SYS_ERR_BUFFER_TOO_SMALL = -10,
  SYS_ERR_TIMED_OUT = -11,
  SYS_ERR_UNSUPPORTED = -12,
  SYS_ERR_BUSY = -13,
};

// Capability rights. SYSCALL_CAP_COPY takes a mask of those to keep, or
// CAP_RIGHT_NONE to keep them all.
#define CAP_RIGHT_NONE 0u
#define CAP_RIGHT_READ (1u << 0)
#define CAP_RIGHT_WRITE (1u << 1)
#define CAP_RIGHT_CALL (1u << 2)
// Allows it to be sent through a channel.
#define CAP_RIGHT_GRANT (1u << 3)

// Reserved Initial Capability Slots
#define CAP_SLOT_NULL 0
#define CAP_SLOT_VSPACE 1
#define CAP_SLOT_CNODE 2
#define CAP_SLOT_TASK 3
// Read-only memory range holding the initramfs archive
#define CAP_SLOT_INITRAMFS 4
// Memory range of the PCI configuration space, if the machine has one
#define CAP_SLOT_PCI_CONFIG 5
// Memory range from which PCI device registers (BARs) are allocated
#define CAP_SLOT_PCI_MEMORY 6
// PCI host bridge, from which DMA contexts are created
#define CAP_SLOT_PCI_BRIDGE 7
// Read-only memory range holding the device tree
#define CAP_SLOT_DEVICE_TREE 8
// Interrupt lines, if the machine has a supported controller
#define CAP_SLOT_IRQ_LINES 9
// The right to use the registers of any device which the kernel does not use
#define CAP_SLOT_DEVICE_MEMORY 10
// Memory range from which 64-bit PCI device registers (BARs) are allocated
#define CAP_SLOT_PCI_MEMORY64 11
// The right to power off or reboot the machine
#define CAP_SLOT_POWER 12

// Special slot specifier to request the next free slot
#define CAP_SLOT_ANY ((uint32_t)-1)

// Memory Mapping Protection Flags
#define PROT_NONE 0
#define PROT_READ (1u << 0)
#define PROT_WRITE (1u << 1)
#define PROT_EXEC (1u << 2)
#define PROT_USER (1u << 3)
