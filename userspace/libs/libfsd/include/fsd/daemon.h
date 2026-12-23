#pragma once

// Capabilities which a filesystem on a disk is started with.

// Client end of a channel to the disk, which speaks the protocol in
// blk/protocol.h.
#define FSD_DAEMON_SLOT_DISK 10
// Server end of a channel to the root directory. It is closed if the filesystem
// cannot be used.
#define FSD_DAEMON_SLOT_ROOT 11
// Frame with the date, as described in program/clock.h. May be empty.
#define FSD_DAEMON_SLOT_CLOCK 12
