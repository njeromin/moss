#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FSD_PROTOCOL_VERSION 1
// These include the terminating null byte.
#define FSD_MAX_PATH_LEN 1024
#define FSD_MAX_NAME_LEN 256
#define FSD_MAX_LABEL_LEN 64
#define FSD_MAX_PAYLOAD_LEN 3584
#define FSD_MAX_DIRENTS_PER_RESP 13

// Protocol opcodes
enum fsd_opcode {
  FSD_OP_OPEN = 1,
  FSD_OP_CLOSE = 2,
  FSD_OP_READ = 3,
  FSD_OP_WRITE = 4,
  FSD_OP_STAT = 5,
  FSD_OP_READDIR = 6,
  FSD_OP_CREATE = 7,
  FSD_OP_UNLINK = 8,
  FSD_OP_TRUNCATE = 9,
  FSD_OP_RENAME = 10,
  FSD_OP_SYNC = 11,
  FSD_OP_INFO = 12,
};

// Node classifications
enum fsd_node_type {
  FSD_NODE_FILE = 1,
  FSD_NODE_DIR = 2,
  // These are listed in directories, but cannot be opened.
  FSD_NODE_SYMLINK = 3,
  FSD_NODE_OTHER = 4,
};

// Open and create flags
enum fsd_open_flags {
  FSD_OPEN_READ = (1u << 0),
  // Needed to write to a file or change its size. Not for directories.
  FSD_OPEN_WRITE = (1u << 1),
  FSD_OPEN_CREATE = (1u << 2),
  // Remove what is in the file. Needs FSD_OPEN_WRITE.
  FSD_OPEN_TRUNCATE = (1u << 3),
  FSD_OPEN_DIRECTORY = (1u << 4),
  // For passing on to another program. Whatever it opens through the new connection
  // is limited to half of the connections which the opener can have.
  FSD_OPEN_NEW_CLIENT = (1u << 5),
};

// Protocol status and error codes
enum fsd_status {
  FSD_SUCCESS = 0,
  FSD_ERR_INVALID_ARG = -1,
  FSD_ERR_NOT_FOUND = -2,
  FSD_ERR_ALREADY_EXISTS = -3,
  FSD_ERR_NOT_DIR = -4,
  FSD_ERR_IS_DIR = -5,
  FSD_ERR_NO_SPACE = -6,
  FSD_ERR_ACCESS_DENIED = -7,
  FSD_ERR_IO = -8,
  FSD_ERR_NOT_SUPPORTED = -9,
  FSD_ERR_NAME_TOO_LONG = -10,
  FSD_ERR_NO_CONNECTION = -11,
  FSD_ERR_READ_ONLY = -12,
  FSD_ERR_CORRUPT = -13,
  FSD_ERR_TOO_LARGE = -14,
  FSD_ERR_NOT_EMPTY = -15,
  // These come from namespace/files.h, not from a server.
  FSD_ERR_BUSY = -16,  // The namespace needs it where it is.
  FSD_ERR_OTHER_FILESYSTEM = -17,
};

// Common message framing header
struct fsd_msg_header {
  uint32_t txid;
  uint16_t version;
  uint16_t opcode;
  int32_t status;
  uint32_t payload_len;
};

// Node metadata attributes
struct fsd_attr {
  uint64_t inode;
  uint64_t size;
  uint32_t type;  // enum fsd_node_type
  uint32_t permissions;
  int64_t modified;  // In nanoseconds since 1970, or zero if not known.
};

// Directory entry format
struct fsd_dirent {
  uint64_t inode;
  uint32_t type;  // enum fsd_node_type
  uint32_t name_len;
  char name[FSD_MAX_NAME_LEN];
};

#define FSD_UUID_LEN 16

// What tells a filesystem apart from others. Neither has to be unique.
struct fsd_info {
  char label[FSD_MAX_LABEL_LEN];  // Empty if it has none.
  uint8_t uuid[FSD_UUID_LEN];     // Zero if it has none.
};

// Operation payload structures

// FSD_OP_OPEN
// Note: When issuing FSD_OP_OPEN, the client passes the new channel endpoint
// in transferred capability slot 0.
// The path is relative to the directory of the channel, even if it starts with a
// slash. It cannot contain "..", so a channel only gives access to what is below
// its directory.
struct fsd_open_req {
  uint32_t flags;
  uint32_t path_len;
  char path[FSD_MAX_PATH_LEN];
};

struct fsd_open_resp {
  struct fsd_attr attr;
};

// FSD_OP_READ
struct fsd_read_req {
  uint64_t offset;
  uint32_t count;
};

struct fsd_read_resp {
  uint32_t actual_bytes;
  uint8_t data[FSD_MAX_PAYLOAD_LEN];
};

// FSD_OP_WRITE
struct fsd_write_req {
  uint64_t offset;
  uint32_t count;
  uint8_t data[FSD_MAX_PAYLOAD_LEN];
};

struct fsd_write_resp {
  uint32_t actual_bytes;
};

// FSD_OP_STAT
struct fsd_stat_req {
  uint32_t reserved;
};

struct fsd_stat_resp {
  struct fsd_attr attr;
};

// FSD_OP_READDIR
struct fsd_readdir_req {
  uint64_t cookie;
  uint32_t max_entries;
};

struct fsd_readdir_resp {
  uint64_t next_cookie;
  uint32_t count;
  struct fsd_dirent entries[FSD_MAX_DIRENTS_PER_RESP];
};

// FSD_OP_CREATE
struct fsd_create_req {
  uint32_t type;
  uint32_t name_len;
  char name[FSD_MAX_NAME_LEN];
};

struct fsd_create_resp {
  struct fsd_attr attr;
};

// FSD_OP_UNLINK
struct fsd_unlink_req {
  uint32_t type;  // FSD_NODE_DIR for an empty directory, or else anything other.
  uint32_t name_len;
  char name[FSD_MAX_NAME_LEN];
};

struct fsd_unlink_resp {
  uint32_t reserved;
};

// FSD_OP_TRUNCATE
struct fsd_truncate_req {
  uint64_t size;
};

struct fsd_truncate_resp {
  uint64_t new_size;
};

// FSD_OP_RENAME
// Both paths are relative to the directory of the channel, as for FSD_OP_OPEN. What has
// the new path is replaced, unless only one of them is a directory, or it is a directory
// which is not empty.
struct fsd_rename_req {
  char path[FSD_MAX_PATH_LEN];
  char new_path[FSD_MAX_PATH_LEN];
};

// FSD_OP_INFO
struct fsd_info_resp {
  struct fsd_info info;
};

// FSD_OP_SYNC has no data. Once it succeeds, all earlier changes are on the disk.
