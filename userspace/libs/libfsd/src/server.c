#include <fsd/server.h>

#include <stdlib.h>
#include <string.h>
#include <syscall.h>
#include <common/memory.h>
#include <common/strings.h>
#include <common/syscall.h>
#include "helpers.h"

_Static_assert(FSD_SERVER_GROUPS <= 64, "each group has a notification bit");
_Static_assert(sizeof(struct fsd_msg_header) +
                       sizeof(struct fsd_readdir_resp) <=
                   CHANNEL_MAX_MESSAGE_BYTES,
               "a full directory response fits in a message");

static void fsd_server_send_reply(struct fsd_connection* conn, uint32_t txid,
                                  uint16_t opcode, int32_t status,
                                  const void* payload, size_t payload_len) {
  _Alignas(struct fsd_msg_header) uint8_t send_buf[CHANNEL_MAX_MESSAGE_BYTES];
  struct fsd_msg_header* hdr = (struct fsd_msg_header*)send_buf;
  hdr->txid = txid;
  hdr->version = FSD_PROTOCOL_VERSION;
  hdr->opcode = opcode;
  hdr->status = status;
  hdr->payload_len = (uint32_t)payload_len;

  if (payload != NULL && payload_len > 0) {
    memory_copy(send_buf + sizeof(struct fsd_msg_header), payload, payload_len);
  }

  size_t total_len = sizeof(struct fsd_msg_header) + payload_len;
  // The client may be waiting for this, or may never read its replies.
  if (sys_channel_write(conn->channel_slot, send_buf, total_len, NULL, 0) !=
      SYS_OK) {
    conn->failed = true;
  }
}

static void fsd_server_retain(struct fsd_server* server, void* node) {
  if (server->ops->retain_node != NULL) {
    server->ops->retain_node(server->fs_ctx, node);
  }
}

static void fsd_server_release(struct fsd_server* server, void* node) {
  if (server->ops->release_node != NULL) {
    server->ops->release_node(server->fs_ctx, node);
  }
}

// Count a new connection, and start a new client for it if asked to. Returns the
// client, or NULL if it has too many connections already.
static struct fsd_client* fsd_client_charge(struct fsd_client* client,
                                            bool start_new) {
  struct fsd_client* created = NULL;
  if (start_new) {
    created = malloc(sizeof(*created));
    if (created == NULL) {
      return NULL;
    }
    *created = (struct fsd_client){
        .parent = client,
        .limit =
            client != NULL ? client->limit / 2 : FSD_SERVER_MAX_CONNECTIONS,
    };
    client = created;
  }
  for (struct fsd_client* at = client; at != NULL; at = at->parent) {
    if (at->connections >= at->limit) {
      free(created);
      return NULL;
    }
  }
  for (struct fsd_client* at = client; at != NULL; at = at->parent) {
    ++at->connections;
  }
  return client;
}

static void fsd_client_uncharge(struct fsd_client* client) {
  while (client != NULL) {
    struct fsd_client* parent = client->parent;
    if (--client->connections == 0) {
      free(client);
    }
    client = parent;
  }
}

// Register a channel for a node. On success, this takes over the capability and one
// reference to the node.
static int fsd_server_add_connection(struct fsd_server* server,
                                     uint32_t channel_slot, void* node,
                                     bool is_dir, bool writable,
                                     struct fsd_client* client,
                                     bool new_client) {
  struct fsd_connection* conn = malloc(sizeof(*conn));
  if (conn == NULL) {
    return FSD_ERR_NO_SPACE;
  }
  client = fsd_client_charge(client, new_client);
  if (client == NULL) {
    free(conn);
    return FSD_ERR_NO_SPACE;
  }
  // A signal means looking at the whole group, so keep them small.
  size_t group = 0;
  for (size_t i = 1; i < FSD_SERVER_GROUPS; ++i) {
    if (server->group_sizes[i] < server->group_sizes[group]) {
      group = i;
    }
  }
  // This also wakes the server for messages which are already waiting.
  if (sys_channel_bind(channel_slot, SIGNAL_READABLE | SIGNAL_PEER_CLOSED,
                       server->wake, 1ULL << group) != SYS_OK) {
    fsd_client_uncharge(client);
    free(conn);
    return FSD_ERR_INVALID_ARG;
  }
  *conn = (struct fsd_connection){
      .next = server->groups[group],
      .group = group,
      .client = client,
      .channel_slot = channel_slot,
      .node = node,
      .is_dir = is_dir,
      .writable = writable,
  };
  if (conn->next != NULL) {
    conn->next->prev = conn;
  }
  server->groups[group] = conn;
  ++server->group_sizes[group];
  ++server->active_connections;
  return FSD_SUCCESS;
}

static void fsd_server_close_connection(struct fsd_server* server,
                                        struct fsd_connection* conn) {
  if (conn->prev != NULL) {
    conn->prev->next = conn->next;
  } else {
    server->groups[conn->group] = conn->next;
  }
  if (conn->next != NULL) {
    conn->next->prev = conn->prev;
  }
  --server->group_sizes[conn->group];
  --server->active_connections;
  fsd_server_release(server, conn->node);
  sys_cap_delete(conn->channel_slot);
  fsd_client_uncharge(conn->client);
  free(conn);
}

int fsd_server_init(struct fsd_server* server, const struct fsd_ops* ops,
                    void* fs_ctx, uint32_t root_channel_slot, void* root_node) {
  if (server == NULL || ops == NULL || root_channel_slot == 0 ||
      root_node == NULL) {
    return FSD_ERR_INVALID_ARG;
  }
  *server = (struct fsd_server){.ops = ops, .fs_ctx = fs_ctx};
  if (sys_notification_create(CAP_SLOT_ANY, &server->wake) != SYS_OK) {
    return FSD_ERR_NO_SPACE;
  }
  return fsd_server_add_connection(server, root_channel_slot, root_node, true,
                                   false, NULL, true);
}

static void fsd_server_handle_open(struct fsd_server* server,
                                   struct fsd_connection* conn,
                                   const struct fsd_msg_header* hdr,
                                   const uint8_t* payload, size_t payload_len,
                                   const uint32_t* recv_caps, size_t num_caps) {
  uint32_t client_cap = (num_caps > 0) ? recv_caps[0] : 0;

  if (payload_len < sizeof(struct fsd_open_req)) {
    if (client_cap != 0) {
      sys_cap_delete(client_cap);
    }
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_INVALID_ARG,
                          NULL, 0);
    return;
  }

  const struct fsd_open_req* req = (const struct fsd_open_req*)payload;
  void* curr_node = conn->node;
  bool curr_is_dir = conn->is_dir;

  // Whether this holds its own reference, rather than using the connection's.
  bool owns_node = false;
  char comp[FSD_MAX_NAME_LEN];
  const char* path_ptr = req->path;
  const char* remaining = NULL;
  int status = FSD_SUCCESS;

  if (strnlen(req->path, sizeof(req->path)) == sizeof(req->path)) {
    status = FSD_ERR_INVALID_ARG;
  } else if ((req->flags &
              (FSD_OPEN_WRITE | FSD_OPEN_CREATE | FSD_OPEN_TRUNCATE)) &&
             server->ops->write == NULL) {
    status = FSD_ERR_READ_ONLY;
  } else if ((req->flags & FSD_OPEN_TRUNCATE) &&
             !(req->flags & FSD_OPEN_WRITE)) {
    status = FSD_ERR_INVALID_ARG;
  }

  while (status == FSD_SUCCESS && path_ptr != NULL) {
    int found =
        fsd_path_next_component(path_ptr, comp, sizeof(comp), &remaining);
    if (found <= 0) {
      status = found;
      break;
    }
    if (!curr_is_dir) {
      status = FSD_ERR_NOT_DIR;
      break;
    }
    path_ptr = remaining;
    if (strcmp(comp, ".") == 0) {
      continue;
    }
    if (strcmp(comp, "..") == 0) {
      status = FSD_ERR_ACCESS_DENIED;
      break;
    }
    if (server->ops->lookup == NULL) {
      status = FSD_ERR_NOT_SUPPORTED;
      break;
    }

    void* next_node = NULL;
    bool next_is_dir = false;
    status = server->ops->lookup(server->fs_ctx, curr_node, comp, &next_node,
                                 &next_is_dir);

    // If not found and this is the last component and create flag was given
    if (status == FSD_ERR_NOT_FOUND && remaining == NULL &&
        (req->flags & FSD_OPEN_CREATE)) {
      if (server->ops->create == NULL) {
        status = FSD_ERR_NOT_SUPPORTED;
        break;
      }
      uint32_t create_type =
          (req->flags & FSD_OPEN_DIRECTORY) ? FSD_NODE_DIR : FSD_NODE_FILE;
      status = server->ops->create(server->fs_ctx, curr_node, comp, create_type,
                                   &next_node);
      next_is_dir = (create_type == FSD_NODE_DIR);
    }

    if (status == FSD_SUCCESS) {
      if (owns_node) {
        fsd_server_release(server, curr_node);
      }
      curr_node = next_node;
      curr_is_dir = next_is_dir;
      owns_node = true;
    }
  }

  if (status == FSD_SUCCESS && (req->flags & FSD_OPEN_DIRECTORY) &&
      !curr_is_dir) {
    status = FSD_ERR_NOT_DIR;
  }
  if (status == FSD_SUCCESS && (req->flags & FSD_OPEN_WRITE) && curr_is_dir) {
    status = FSD_ERR_IS_DIR;
  }
  if (status == FSD_SUCCESS && (req->flags & FSD_OPEN_TRUNCATE)) {
    status = server->ops->truncate != NULL
                 ? server->ops->truncate(server->fs_ctx, curr_node, 0)
                 : FSD_ERR_NOT_SUPPORTED;
  }

  // Obtain node attributes
  struct fsd_open_resp resp;
  memory_set(&resp, 0, sizeof(resp));
  if (status == FSD_SUCCESS && server->ops->getattr != NULL) {
    status = server->ops->getattr(server->fs_ctx, curr_node, &resp.attr);
  }

  // If client provided a capability endpoint, bind it to the discovered node
  if (status == FSD_SUCCESS && client_cap != 0) {
    if (!owns_node) {
      fsd_server_retain(server, curr_node);
      owns_node = true;
    }
    status = fsd_server_add_connection(server, client_cap, curr_node,
                                       curr_is_dir,
                                       (req->flags & FSD_OPEN_WRITE) != 0,
                                       conn->client,
                                       (req->flags & FSD_OPEN_NEW_CLIENT) != 0);
    if (status == FSD_SUCCESS) {
      client_cap = 0;
      owns_node = false;
    }
  }

  if (owns_node) {
    fsd_server_release(server, curr_node);
  }
  if (client_cap != 0) {
    sys_cap_delete(client_cap);
  }
  fsd_server_send_reply(conn, hdr->txid, hdr->opcode, status,
                        status == FSD_SUCCESS ? &resp : NULL,
                        status == FSD_SUCCESS ? sizeof(resp) : 0);
}

static void fsd_server_handle_read(struct fsd_server* server,
                                   struct fsd_connection* conn,
                                   const struct fsd_msg_header* hdr,
                                   const uint8_t* payload, size_t payload_len) {
  if (conn->is_dir) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_IS_DIR, NULL,
                          0);
    return;
  }

  if (payload_len < sizeof(struct fsd_read_req)) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_INVALID_ARG,
                          NULL, 0);
    return;
  }

  const struct fsd_read_req* req = (const struct fsd_read_req*)payload;
  if (server->ops->read == NULL) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_NOT_SUPPORTED,
                          NULL, 0);
    return;
  }

  struct fsd_read_resp resp;
  memory_set(&resp, 0, sizeof(resp));
  size_t to_read = req->count;
  if (to_read > FSD_MAX_PAYLOAD_LEN) {
    to_read = FSD_MAX_PAYLOAD_LEN;
  }

  size_t actual_read = 0;
  int err = server->ops->read(server->fs_ctx, conn->node, req->offset,
                              resp.data, to_read, &actual_read);
  if (err != FSD_SUCCESS) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, err, NULL, 0);
    return;
  }

  resp.actual_bytes = (uint32_t)actual_read;
  size_t reply_payload_size =
      offsetof(struct fsd_read_resp, data) + actual_read;
  fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_SUCCESS, &resp,
                        reply_payload_size);
}

static void fsd_server_handle_write(struct fsd_server* server,
                                    struct fsd_connection* conn,
                                    const struct fsd_msg_header* hdr,
                                    const uint8_t* payload,
                                    size_t payload_len) {
  if (conn->is_dir) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_IS_DIR, NULL,
                          0);
    return;
  }

  // The message only includes the part of the data which is used.
  const size_t header_len = offsetof(struct fsd_write_req, data);
  if (payload_len < header_len ||
      ((const struct fsd_write_req*)payload)->count >
          payload_len - header_len) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_INVALID_ARG,
                          NULL, 0);
    return;
  }

  const struct fsd_write_req* req = (const struct fsd_write_req*)payload;
  if (server->ops->write == NULL) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_READ_ONLY, NULL,
                          0);
    return;
  }

  if (!conn->writable) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_ACCESS_DENIED,
                          NULL, 0);
    return;
  }

  size_t to_write = req->count;
  if (to_write > FSD_MAX_PAYLOAD_LEN) {
    to_write = FSD_MAX_PAYLOAD_LEN;
  }

  size_t actual_written = 0;
  int err = server->ops->write(server->fs_ctx, conn->node, req->offset,
                               req->data, to_write, &actual_written);
  if (err != FSD_SUCCESS) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, err, NULL, 0);
    return;
  }

  struct fsd_write_resp resp;
  resp.actual_bytes = (uint32_t)actual_written;
  fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_SUCCESS, &resp,
                        sizeof(resp));
}

static void fsd_server_handle_stat(struct fsd_server* server,
                                   struct fsd_connection* conn,
                                   const struct fsd_msg_header* hdr) {
  if (server->ops->getattr == NULL) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_NOT_SUPPORTED,
                          NULL, 0);
    return;
  }

  struct fsd_stat_resp resp;
  memory_set(&resp, 0, sizeof(resp));
  int err = server->ops->getattr(server->fs_ctx, conn->node, &resp.attr);
  if (err != FSD_SUCCESS) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, err, NULL, 0);
    return;
  }

  fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_SUCCESS, &resp,
                        sizeof(resp));
}

static void fsd_server_handle_readdir(struct fsd_server* server,
                                      struct fsd_connection* conn,
                                      const struct fsd_msg_header* hdr,
                                      const uint8_t* payload,
                                      size_t payload_len) {
  if (!conn->is_dir) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_NOT_DIR, NULL,
                          0);
    return;
  }

  if (payload_len < sizeof(struct fsd_readdir_req)) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_INVALID_ARG,
                          NULL, 0);
    return;
  }

  const struct fsd_readdir_req* req = (const struct fsd_readdir_req*)payload;
  if (server->ops->readdir == NULL) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_NOT_SUPPORTED,
                          NULL, 0);
    return;
  }

  struct fsd_readdir_resp resp;
  memory_set(&resp, 0, sizeof(resp));
  uint64_t cookie = req->cookie;
  size_t count = 0;

  size_t max_req = req->max_entries;
  if (max_req == 0 || max_req > FSD_MAX_DIRENTS_PER_RESP) {
    max_req = FSD_MAX_DIRENTS_PER_RESP;
  }

  int err = server->ops->readdir(server->fs_ctx, conn->node, &cookie,
                                 resp.entries, max_req, &count);
  if (err != FSD_SUCCESS) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, err, NULL, 0);
    return;
  }

  resp.next_cookie = cookie;
  resp.count = (uint32_t)count;

  size_t payload_size = offsetof(struct fsd_readdir_resp, entries) +
                        (count * sizeof(struct fsd_dirent));
  fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_SUCCESS, &resp,
                        payload_size);
}

static void fsd_server_handle_create(struct fsd_server* server,
                                     struct fsd_connection* conn,
                                     const struct fsd_msg_header* hdr,
                                     const uint8_t* payload, size_t payload_len,
                                     const uint32_t* recv_caps,
                                     size_t num_caps) {
  uint32_t client_cap = (num_caps > 0) ? recv_caps[0] : 0;

  if (!conn->is_dir) {
    if (client_cap != 0) {
      sys_cap_delete(client_cap);
    }
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_NOT_DIR, NULL,
                          0);
    return;
  }

  if (payload_len < sizeof(struct fsd_create_req) ||
      !fsd_name_valid(((const struct fsd_create_req*)payload)->name)) {
    if (client_cap != 0) {
      sys_cap_delete(client_cap);
    }
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_INVALID_ARG,
                          NULL, 0);
    return;
  }

  const struct fsd_create_req* req = (const struct fsd_create_req*)payload;
  if (server->ops->create == NULL) {
    if (client_cap != 0) {
      sys_cap_delete(client_cap);
    }
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_READ_ONLY, NULL,
                          0);
    return;
  }

  void* new_node = NULL;
  int err = server->ops->create(server->fs_ctx, conn->node, req->name,
                                req->type, &new_node);
  if (err != FSD_SUCCESS) {
    if (client_cap != 0) {
      sys_cap_delete(client_cap);
    }
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, err, NULL, 0);
    return;
  }

  struct fsd_create_resp resp;
  memory_set(&resp, 0, sizeof(resp));
  if (server->ops->getattr != NULL) {
    server->ops->getattr(server->fs_ctx, new_node, &resp.attr);
  }

  if (client_cap != 0) {
    int bind_err = fsd_server_add_connection(server, client_cap, new_node,
                                             req->type == FSD_NODE_DIR,
                                             req->type != FSD_NODE_DIR,
                                             conn->client, false);
    if (bind_err != FSD_SUCCESS) {
      fsd_server_release(server, new_node);
      sys_cap_delete(client_cap);
      fsd_server_send_reply(conn, hdr->txid, hdr->opcode, bind_err, NULL, 0);
      return;
    }
  } else {
    fsd_server_release(server, new_node);
  }

  fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_SUCCESS, &resp,
                        sizeof(resp));
}

static void fsd_server_handle_unlink(struct fsd_server* server,
                                     struct fsd_connection* conn,
                                     const struct fsd_msg_header* hdr,
                                     const uint8_t* payload,
                                     size_t payload_len) {
  if (!conn->is_dir) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_NOT_DIR, NULL,
                          0);
    return;
  }

  if (payload_len < sizeof(struct fsd_unlink_req) ||
      !fsd_name_valid(((const struct fsd_unlink_req*)payload)->name)) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_INVALID_ARG,
                          NULL, 0);
    return;
  }

  const struct fsd_unlink_req* req = (const struct fsd_unlink_req*)payload;
  if (server->ops->unlink == NULL) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_READ_ONLY, NULL,
                          0);
    return;
  }

  int err = server->ops->unlink(server->fs_ctx, conn->node, req->name,
                                req->type == FSD_NODE_DIR);
  if (err != FSD_SUCCESS) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, err, NULL, 0);
    return;
  }

  struct fsd_unlink_resp resp;
  resp.reserved = 0;
  fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_SUCCESS, &resp,
                        sizeof(resp));
}

static void fsd_server_handle_truncate(struct fsd_server* server,
                                       struct fsd_connection* conn,
                                       const struct fsd_msg_header* hdr,
                                       const uint8_t* payload,
                                       size_t payload_len) {
  if (conn->is_dir) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_IS_DIR, NULL,
                          0);
    return;
  }

  if (payload_len < sizeof(struct fsd_truncate_req)) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_INVALID_ARG,
                          NULL, 0);
    return;
  }

  const struct fsd_truncate_req* req = (const struct fsd_truncate_req*)payload;
  if (server->ops->truncate == NULL) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_READ_ONLY, NULL,
                          0);
    return;
  }

  if (!conn->writable) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_ERR_ACCESS_DENIED,
                          NULL, 0);
    return;
  }

  int err = server->ops->truncate(server->fs_ctx, conn->node, req->size);
  if (err != FSD_SUCCESS) {
    fsd_server_send_reply(conn, hdr->txid, hdr->opcode, err, NULL, 0);
    return;
  }

  struct fsd_truncate_resp resp;
  resp.new_size = req->size;
  fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_SUCCESS, &resp,
                        sizeof(resp));
}

// Find the directory which the last component of a path is in. It comes with its own
// reference.
static int fsd_server_find_parent(struct fsd_server* server, void* node,
                                  const char path[FSD_MAX_PATH_LEN],
                                  void** out_parent,
                                  char name[FSD_MAX_NAME_LEN]) {
  if (strnlen(path, FSD_MAX_PATH_LEN) == FSD_MAX_PATH_LEN) {
    return FSD_ERR_INVALID_ARG;
  }
  const char* remaining = NULL;
  int status =
      fsd_path_next_component(path, name, FSD_MAX_NAME_LEN, &remaining);
  if (status <= 0) {
    return status == 0 ? FSD_ERR_INVALID_ARG : status;
  }
  if (server->ops->lookup == NULL) {
    return FSD_ERR_NOT_SUPPORTED;
  }
  fsd_server_retain(server, node);
  status = FSD_SUCCESS;
  while (status == FSD_SUCCESS && remaining != NULL) {
    if (strcmp(name, "..") == 0) {
      status = FSD_ERR_ACCESS_DENIED;
    } else if (strcmp(name, ".") != 0) {
      void* next = NULL;
      bool is_dir = false;
      status = server->ops->lookup(server->fs_ctx, node, name, &next, &is_dir);
      if (status == FSD_SUCCESS) {
        fsd_server_release(server, node);
        node = next;
        status = is_dir ? FSD_SUCCESS : FSD_ERR_NOT_DIR;
      }
    }
    if (status == FSD_SUCCESS) {
      int found = fsd_path_next_component(remaining, name, FSD_MAX_NAME_LEN,
                                          &remaining);
      status = found > 0 ? FSD_SUCCESS : found;
    }
  }
  if (status == FSD_SUCCESS && !fsd_name_valid(name)) {
    status = FSD_ERR_INVALID_ARG;
  }
  if (status != FSD_SUCCESS) {
    fsd_server_release(server, node);
    return status;
  }
  *out_parent = node;
  return FSD_SUCCESS;
}

static int fsd_server_rename(struct fsd_server* server,
                             struct fsd_connection* conn,
                             const uint8_t* payload, size_t payload_len) {
  if (!conn->is_dir) {
    return FSD_ERR_NOT_DIR;
  }
  if (payload_len < sizeof(struct fsd_rename_req)) {
    return FSD_ERR_INVALID_ARG;
  }
  if (server->ops->rename == NULL) {
    return FSD_ERR_READ_ONLY;
  }
  const struct fsd_rename_req* req = (const struct fsd_rename_req*)payload;
  void* parent;
  void* new_parent;
  char name[FSD_MAX_NAME_LEN];
  char new_name[FSD_MAX_NAME_LEN];
  int status =
      fsd_server_find_parent(server, conn->node, req->path, &parent, name);
  if (status != FSD_SUCCESS) {
    return status;
  }
  status = fsd_server_find_parent(server, conn->node, req->new_path,
                                  &new_parent, new_name);
  if (status == FSD_SUCCESS) {
    status = server->ops->rename(server->fs_ctx, parent, name, new_parent,
                                 new_name);
    fsd_server_release(server, new_parent);
  }
  fsd_server_release(server, parent);
  return status;
}

// Handle the next message of a connection, or close it if it is finished. Returns
// false if there is no message.
static bool fsd_server_dispatch_message(struct fsd_server* server,
                                        struct fsd_connection* conn) {
  _Alignas(struct fsd_msg_header) uint8_t in_buf[CHANNEL_MAX_MESSAGE_BYTES];
  uint32_t recv_caps[CHANNEL_MAX_MESSAGE_CAPS];
  size_t actual_bytes = 0;
  size_t actual_caps = 0;

  int err = sys_channel_read(conn->channel_slot, in_buf, sizeof(in_buf),
                             &actual_bytes, recv_caps, CHANNEL_MAX_MESSAGE_CAPS,
                             &actual_caps);
  if (err == SYS_ERR_WOULD_BLOCK) {
    return false;
  }

  const struct fsd_msg_header* hdr = (const struct fsd_msg_header*)in_buf;
  bool valid = err == SYS_OK && actual_bytes >= sizeof(*hdr) &&
               hdr->version == FSD_PROTOCOL_VERSION;
  // Only these use a capability, and only one.
  bool uses_cap =
      valid && (hdr->opcode == FSD_OP_OPEN || hdr->opcode == FSD_OP_CREATE);
  for (size_t i = uses_cap ? 1 : 0; i < actual_caps; i++) {
    sys_cap_delete(recv_caps[i]);
  }
  if (!valid) {
    fsd_server_close_connection(server, conn);
    return true;
  }

  const uint8_t* payload = in_buf + sizeof(struct fsd_msg_header);
  size_t payload_len = actual_bytes - sizeof(struct fsd_msg_header);

  switch (hdr->opcode) {
    case FSD_OP_OPEN:
      {
        fsd_server_handle_open(server, conn, hdr, payload, payload_len,
                               recv_caps, actual_caps);
        break;
      }
    case FSD_OP_READ:
      {
        fsd_server_handle_read(server, conn, hdr, payload, payload_len);
        break;
      }
    case FSD_OP_WRITE:
      {
        fsd_server_handle_write(server, conn, hdr, payload, payload_len);
        break;
      }
    case FSD_OP_STAT:
      {
        fsd_server_handle_stat(server, conn, hdr);
        break;
      }
    case FSD_OP_READDIR:
      {
        fsd_server_handle_readdir(server, conn, hdr, payload, payload_len);
        break;
      }
    case FSD_OP_CREATE:
      {
        fsd_server_handle_create(server, conn, hdr, payload, payload_len,
                                 recv_caps, actual_caps);
        break;
      }
    case FSD_OP_UNLINK:
      {
        fsd_server_handle_unlink(server, conn, hdr, payload, payload_len);
        break;
      }
    case FSD_OP_TRUNCATE:
      {
        fsd_server_handle_truncate(server, conn, hdr, payload, payload_len);
        break;
      }
    case FSD_OP_RENAME:
      {
        int status = fsd_server_rename(server, conn, payload, payload_len);
        fsd_server_send_reply(conn, hdr->txid, hdr->opcode, status, NULL, 0);
        break;
      }
    case FSD_OP_SYNC:
      {
        int status = server->ops->sync != NULL
                         ? server->ops->sync(server->fs_ctx)
                         : FSD_SUCCESS;
        fsd_server_send_reply(conn, hdr->txid, hdr->opcode, status, NULL, 0);
        break;
      }
    case FSD_OP_INFO:
      {
        struct fsd_info_resp resp;
        memory_set(&resp, 0, sizeof(resp));
        int status = server->ops->info != NULL
                         ? server->ops->info(server->fs_ctx, &resp.info)
                         : FSD_ERR_NOT_SUPPORTED;
        fsd_server_send_reply(conn, hdr->txid, hdr->opcode, status, &resp,
                              status == FSD_SUCCESS ? sizeof(resp) : 0);
        break;
      }
    case FSD_OP_CLOSE:
      {
        fsd_server_send_reply(conn, hdr->txid, hdr->opcode, FSD_SUCCESS, NULL,
                              0);
        conn->failed = true;
        break;
      }
    default:
      {
        fsd_server_send_reply(conn, hdr->txid, hdr->opcode,
                              FSD_ERR_NOT_SUPPORTED, NULL, 0);
        break;
      }
  }
  if (conn->failed) {
    fsd_server_close_connection(server, conn);
  }
  return true;
}

int fsd_server_step(struct fsd_server* server, uint64_t timeout_ns) {
  if (server == NULL || server->active_connections == 0) {
    return FSD_ERR_NO_CONNECTION;
  }

  uint64_t bits = 0;
  int err = sys_notification_wait(server->wake,
                                  server->pending != 0 ? 0 : timeout_ns, &bits);
  if (err != SYS_OK && err != SYS_ERR_WOULD_BLOCK && err != SYS_ERR_TIMED_OUT) {
    return FSD_ERR_IO;
  }
  if (err == SYS_OK) {
    server->pending |= bits;
  }

  // One message each, so that a busy client does not hold up the others.
  uint64_t ready = server->pending;
  for (size_t i = 0; i < FSD_SERVER_GROUPS; ++i) {
    if (!(ready & (1ULL << i))) {
      continue;
    }
    bool more = false;
    struct fsd_connection* conn = server->groups[i];
    while (conn != NULL) {
      struct fsd_connection* next = conn->next;  // It may close.
      more |= fsd_server_dispatch_message(server, conn);
      conn = next;
    }
    if (!more) {
      server->pending &= ~(1ULL << i);
    }
  }
  return FSD_SUCCESS;
}

int fsd_server_run(struct fsd_server* server) {
  if (server == NULL) {
    return FSD_ERR_INVALID_ARG;
  }

  while (!server->should_terminate && server->active_connections > 0) {
    int err = fsd_server_step(server, TIMEOUT_FOREVER);
    if (err != FSD_SUCCESS) {
      return err;
    }
  }

  return FSD_SUCCESS;
}
