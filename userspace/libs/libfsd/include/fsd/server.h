#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <fsd/protocol.h>

// Limits the memory which clients can make the server use.
#define FSD_SERVER_MAX_CONNECTIONS 4096
// Connections share the bits of the server's notification.
#define FSD_SERVER_GROUPS 64

// Backend filesystem operations interface to be implemented by filesystem drivers (e.g. ext2d, ramfsd)
// Operations may be NULL. Without write, the filesystem is read-only.
struct fsd_ops {
  // Look up a path component relative to parent_node.
  // out_node: set to opaque handle representing the found node. The server holds a
  // reference to it until it calls release_node, as for nodes made by create.
  // name is never empty, "." or "..".
  // out_is_dir: set to true if directory, false if regular file.
  int (*lookup)(void* fs_ctx, void* parent_node, const char* name,
                void** out_node, bool* out_is_dir);

  // Create a new child node (file or directory) under parent_node.
  int (*create)(void* fs_ctx, void* parent_node, const char* name,
                uint32_t type, void** out_node);

  // Read data from a regular file node.
  int (*read)(void* fs_ctx, void* node, uint64_t offset, void* buf, size_t len,
              size_t* out_actual);

  // Write data to a regular file node, which was opened for writing.
  int (*write)(void* fs_ctx, void* node, uint64_t offset, const void* buf,
               size_t len, size_t* out_actual);

  // Retrieve metadata attributes for a node.
  int (*getattr)(void* fs_ctx, void* node, struct fsd_attr* out_attr);

  // Read directory entries starting from inout_cookie.
  // out_count receives the number of entries populated into out_entries.
  int (*readdir)(void* fs_ctx, void* node, uint64_t* inout_cookie,
                 struct fsd_dirent* out_entries, size_t max_entries,
                 size_t* out_count);

  // Unlink/remove a child entry from a parent directory. It has to be an empty
  // directory if is_dir is set, and may not be a directory otherwise. The server may
  // still have references to it, which stay usable.
  int (*unlink)(void* fs_ctx, void* parent_node, const char* name,
                bool is_dir);

  // Rename a child entry, possibly to another parent directory, replacing what has the
  // new name. The server may have references to both, as for unlink.
  int (*rename)(void* fs_ctx, void* parent_node, const char* name,
                void* new_parent_node, const char* new_name);

  // Truncate/resize a file node.
  int (*truncate)(void* fs_ctx, void* node, uint64_t size);

  // Make sure that all changes are on the disk. Not needed if there are none.
  int (*sync)(void* fs_ctx);

  // Take another reference to a node.
  void (*retain_node)(void* fs_ctx, void* node);

  // Release/dereference a node when a client connection closes.
  void (*release_node)(void* fs_ctx, void* node);

  // Get the label and UUID of the filesystem.
  int (*info)(void* fs_ctx, struct fsd_info* out_info);
};

// Whoever uses a connection and those opened through it, up to any which start
// another client. That one can have half as many connections, which count towards
// this client too. So nobody can use up all of what whoever let them in may have.
struct fsd_client {
  struct fsd_client* parent;
  size_t connections;  // Includes those of clients below. Freed at zero.
  size_t limit;
};

struct fsd_connection {
  struct fsd_connection* next;  // In the same group.
  struct fsd_connection* prev;
  size_t group;
  struct fsd_client* client;
  uint32_t channel_slot;
  void* node;
  bool is_dir;
  bool writable;  // The file was opened for writing.
  bool failed;  // A reply could not be sent, so close it.
};

// Filesystem daemon server context
struct fsd_server {
  const struct fsd_ops* ops;
  void* fs_ctx;
  struct fsd_connection* groups[FSD_SERVER_GROUPS];
  size_t group_sizes[FSD_SERVER_GROUPS];
  size_t active_connections;
  uint32_t wake;     // Notification with one bit for each group.
  uint64_t pending;  // Groups which may have messages.
  bool should_terminate;
};

// Initialise the server with operations, context, and the initial root channel + root node
int fsd_server_init(struct fsd_server* server, const struct fsd_ops* ops,
                    void* fs_ctx, uint32_t root_channel_slot, void* root_node);

// Handle at most one message from each connection, sleeping for up to timeout_ns
// if there are none.
int fsd_server_step(struct fsd_server* server, uint64_t timeout_ns);

// Run the server loop until all connections terminate or should_terminate is set
int fsd_server_run(struct fsd_server* server);
