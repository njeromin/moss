/* Host test of libfsd, with its client and server in one process. Run from the
 repository root:
 cc -std=gnu11 -g -O1 -Wall -Wextra -Werror \
 -fsanitize=undefined -fsanitize-undefined-trap-on-error \
 -Itests/fsd/include -Iuserspace/libs/libfsd/include -Icommon/include \
 tests/fsd/server_test.c userspace/libs/libfsd/src/server.c \
 userspace/libs/libfsd/src/client.c common/memory.c common/strings.c \
 -o /tmp/fsd_server_test && /tmp/fsd_server_test
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syscall.h>
#include <fsd/fsd.h>

#define SLOTS (2 * FSD_SERVER_MAX_CONNECTIONS + 64)
#define QUEUE 64

struct message {
  size_t size;
  uint8_t data[CHANNEL_MAX_MESSAGE_BYTES];
  size_t cap_count;
  uint32_t caps[CHANNEL_MAX_MESSAGE_CAPS];
};

struct endpoint {
  bool used;
  uint32_t peer;  // Zero once it is closed.
  uint32_t bound;
  uint64_t bits;
  size_t first;
  size_t count;
  struct message* queue[QUEUE];
};

static struct endpoint endpoints[SLOTS];
static uint64_t notified;
// No slot below this is free.
static uint32_t first_free = 1;
static struct fsd_server server;

static size_t open_endpoints(void) {
  size_t count = 0;
  for (size_t i = 0; i < SLOTS; ++i) {
    count += endpoints[i].used;
  }
  return count;
}

static struct endpoint* get(uint32_t slot) {
  assert(slot != 0 && slot < SLOTS && endpoints[slot].used);
  return &endpoints[slot];
}

static void raise_signal(struct endpoint* endpoint, uint32_t signal) {
  if (endpoint->bound & signal) {
    notified |= endpoint->bits;
  }
}

int sys_cap_delete(uint32_t slot) {
  struct endpoint* endpoint = get(slot);
  for (; endpoint->count != 0; --endpoint->count) {
    struct message* message = endpoint->queue[endpoint->first++ % QUEUE];
    for (size_t i = 0; i < message->cap_count; ++i) {
      sys_cap_delete(message->caps[i]);
    }
    free(message);
  }
  endpoint->used = false;
  first_free = slot < first_free ? slot : first_free;
  if (endpoint->peer != 0) {
    endpoints[endpoint->peer].peer = 0;
    raise_signal(&endpoints[endpoint->peer], SIGNAL_PEER_CLOSED);
  }
  return SYS_OK;
}

int sys_channel_create(uint32_t flags, uint32_t slot_a, uint32_t slot_b,
                       uint32_t* out_a, uint32_t* out_b) {
  (void)flags;
  (void)slot_a;
  (void)slot_b;
  uint32_t slots[2];
  for (uint32_t i = first_free, found = 0; found < 2; ++i) {
    assert(i < SLOTS);
    if (!endpoints[i].used) {
      slots[found++] = i;
    }
  }
  endpoints[slots[0]] = (struct endpoint){.used = true, .peer = slots[1]};
  endpoints[slots[1]] = (struct endpoint){.used = true, .peer = slots[0]};
  first_free = slots[1] + 1;
  *out_a = slots[0];
  *out_b = slots[1];
  return SYS_OK;
}

int sys_channel_write(uint32_t slot, const void* data, size_t size,
                      const uint32_t* caps, size_t cap_count) {
  struct endpoint* endpoint = get(slot);
  assert(size <= CHANNEL_MAX_MESSAGE_BYTES);
  if (endpoint->peer == 0) {
    return SYS_ERR_PEER_CLOSED;
  }
  struct endpoint* peer = &endpoints[endpoint->peer];
  if (peer->count == QUEUE) {
    return SYS_ERR_WOULD_BLOCK;
  }
  struct message* message = calloc(1, sizeof(*message));
  message->size = size;
  memcpy(message->data, data, size);
  message->cap_count = cap_count;
  for (size_t i = 0; i < cap_count; ++i) {
    get(caps[i]);
    message->caps[i] = caps[i];
  }
  peer->queue[(peer->first + peer->count++) % QUEUE] = message;
  raise_signal(peer, SIGNAL_READABLE);
  return SYS_OK;
}

int sys_channel_read(uint32_t slot, void* data, size_t max_size, size_t* size,
                     uint32_t* caps, size_t max_caps, size_t* cap_count) {
  struct endpoint* endpoint = get(slot);
  if (endpoint->count == 0) {
    return endpoint->peer == 0 ? SYS_ERR_PEER_CLOSED : SYS_ERR_WOULD_BLOCK;
  }
  struct message* message = endpoint->queue[endpoint->first % QUEUE];
  if (message->size > max_size || message->cap_count > max_caps) {
    return SYS_ERR_BUFFER_TOO_SMALL;
  }
  memcpy(data, message->data, message->size);
  *size = message->size;
  *cap_count = message->cap_count;
  for (size_t i = 0; i < message->cap_count; ++i) {
    caps[i] = message->caps[i];
  }
  ++endpoint->first;
  --endpoint->count;
  free(message);
  return SYS_OK;
}

int sys_channel_bind(uint32_t slot, uint32_t signals, uint32_t notification,
                     uint64_t bits) {
  struct endpoint* endpoint = get(slot);
  assert(notification == SLOTS + 1);
  endpoint->bound = signals;
  endpoint->bits = bits;
  if (endpoint->count != 0) {
    raise_signal(endpoint, SIGNAL_READABLE);
  }
  if (endpoint->peer == 0) {
    raise_signal(endpoint, SIGNAL_PEER_CLOSED);
  }
  return SYS_OK;
}

int sys_notification_create(uint32_t slot, uint32_t* out) {
  (void)slot;
  *out = SLOTS + 1;
  return SYS_OK;
}

int sys_notification_wait(uint32_t slot, uint64_t timeout_ns, uint64_t* bits) {
  (void)timeout_ns;
  assert(slot == SLOTS + 1);
  if (notified == 0) {
    return SYS_ERR_WOULD_BLOCK;
  }
  *bits = notified;
  notified = 0;
  return SYS_OK;
}

static void run_server(void) {
  while (server.active_connections != 0 &&
         (notified != 0 || server.pending != 0)) {
    assert(fsd_server_step(&server, 0) == FSD_SUCCESS);
  }
}

// Only the client waits like this. It must always get an answer.
int sys_object_wait_one(uint32_t slot, uint32_t signals, uint64_t timeout_ns,
                        uint32_t* observed) {
  (void)signals;
  (void)timeout_ns;
  (void)observed;
  run_server();
  assert(get(slot)->count != 0 || get(slot)->peer == 0);
  return SYS_OK;
}

int sys_channel_call(uint32_t slot, const struct channel_call* call,
                     uint64_t timeout_ns, size_t* size, size_t* cap_count) {
  static uint32_t next_id = CHANNEL_CALL_ID;
  uint32_t id = next_id++;
  assert(call->request_size >= sizeof(id) && timeout_ns == TIMEOUT_FOREVER);
  uint8_t request[CHANNEL_MAX_MESSAGE_BYTES];
  memcpy(request, call->request, call->request_size);
  memcpy(request, &id, sizeof(id));
  int err = sys_channel_write(slot, request, call->request_size,
                              call->request_caps, call->request_cap_count);
  if (err != SYS_OK) {
    for (size_t i = 0; i < call->request_cap_count; ++i) {
      sys_cap_delete(call->request_caps[i]);
    }
    return err;
  }
  sys_object_wait_one(slot, SIGNAL_READABLE, timeout_ns, NULL);
  size_t caps;
  err = sys_channel_read(slot, call->reply, call->reply_capacity, size,
                         call->reply_caps, call->reply_cap_capacity,
                         cap_count != NULL ? cap_count : &caps);
  if (err == SYS_OK) {
    assert(*size >= sizeof(id) && memcmp(call->reply, &id, sizeof(id)) == 0);
  }
  return err;
}

// A filesystem with a fixed tree: /dir/dir2/file and /file.
struct node {
  const char* name;
  bool is_dir;
  struct node* parent;
  int references;
};

static struct node nodes[] = {
    {"", true, NULL, 0},           {"dir", true, &nodes[0], 0},
    {"dir2", true, &nodes[1], 0},  {"file", false, &nodes[2], 0},
    {"file", false, &nodes[0], 0},
};
#define NODES (sizeof(nodes) / sizeof(nodes[0]))

static int references(void) {
  int count = 0;
  for (size_t i = 0; i < NODES; ++i) {
    assert(nodes[i].references >= 0);
    count += nodes[i].references;
  }
  return count;
}

static int lookup(void* context, void* parent, const char* name, void** out,
                  bool* is_dir) {
  (void)context;
  assert(((struct node*)parent)->references > 0);
  assert(name[0] != '\0' && strcmp(name, ".") != 0 && strcmp(name, "..") != 0);
  for (size_t i = 0; i < NODES; ++i) {
    if (nodes[i].parent == parent && strcmp(nodes[i].name, name) == 0) {
      ++nodes[i].references;
      *out = &nodes[i];
      *is_dir = nodes[i].is_dir;
      return FSD_SUCCESS;
    }
  }
  return FSD_ERR_NOT_FOUND;
}

static int create(void* context, void* parent, const char* name, uint32_t type,
                  void** out) {
  (void)context;
  (void)type;
  assert(((struct node*)parent)->references > 0);
  assert(strlen(name) < FSD_MAX_NAME_LEN && strchr(name, '/') == NULL);
  ++nodes[4].references;
  *out = &nodes[4];
  return FSD_SUCCESS;
}

static uint8_t written[FSD_MAX_PAYLOAD_LEN];

static int read(void* context, void* node, uint64_t offset, void* buffer,
                size_t length, size_t* actual) {
  (void)context;
  assert(((struct node*)node)->references > 0);
  *actual = offset < length ? length - offset : 0;
  if (*actual != 0) {
    memcpy(buffer, written + offset, *actual);
  }
  return FSD_SUCCESS;
}

static int write(void* context, void* node, uint64_t offset, const void* data,
                 size_t length, size_t* actual) {
  (void)context;
  (void)offset;
  assert(((struct node*)node)->references > 0);
  assert(length <= sizeof(written));
  memcpy(written, data, length);
  *actual = length;
  return FSD_SUCCESS;
}

static size_t truncations;

static int unlink_node(void* context, void* parent, const char* name,
                       bool is_dir) {
  (void)context;
  assert(((struct node*)parent)->references > 0);
  return strcmp(name, "dir") != 0 ? FSD_ERR_NOT_FOUND
         : is_dir                 ? FSD_SUCCESS
                                  : FSD_ERR_IS_DIR;
}

static char renamed[600];
static int syncs;

static int rename_node(void* context, void* parent, const char* name,
                       void* new_parent, const char* new_name) {
  (void)context;
  assert(((struct node*)parent)->references > 0 &&
         ((struct node*)new_parent)->references > 0);
  snprintf(renamed, sizeof(renamed), "%d %s %d %s",
           (int)((struct node*)parent - nodes), name,
           (int)((struct node*)new_parent - nodes), new_name);
  return FSD_SUCCESS;
}

static int sync_all(void* context) {
  (void)context;
  ++syncs;
  return FSD_SUCCESS;
}

static int truncate_node(void* context, void* node, uint64_t size) {
  (void)context;
  (void)size;
  assert(((struct node*)node)->references > 0 && !((struct node*)node)->is_dir);
  ++truncations;
  return FSD_SUCCESS;
}

static int getattr(void* context, void* node, struct fsd_attr* attr) {
  (void)context;
  assert(((struct node*)node)->references > 0);
  attr->inode = (uint64_t)((struct node*)node - nodes);
  return FSD_SUCCESS;
}

static int readdir(void* context, void* node, uint64_t* cookie,
                   struct fsd_dirent* entries, size_t max, size_t* count) {
  (void)context;
  assert(((struct node*)node)->is_dir && max <= FSD_MAX_DIRENTS_PER_RESP);
  for (*count = 0; *count < max && *cookie < 30; ++*count, ++*cookie) {
    entries[*count].inode = *cookie;
    entries[*count].name_len = FSD_MAX_NAME_LEN - 1;
    memset(entries[*count].name, 'a', FSD_MAX_NAME_LEN - 1);
  }
  return FSD_SUCCESS;
}

static void retain(void* context, void* node) {
  (void)context;
  ++((struct node*)node)->references;
}

static void release(void* context, void* node) {
  (void)context;
  assert(((struct node*)node)->references-- > 0);
}

static int get_info(void* context, struct fsd_info* info) {
  (void)context;
  // Without an end, which the client has to add.
  memset(info->label, 'l', sizeof(info->label));
  info->uuid[15] = 7;
  return FSD_SUCCESS;
}

static const struct fsd_ops writable = {lookup,  create, read, write,  getattr,
                                        readdir, unlink_node, rename_node, truncate_node, sync_all, retain, release, get_info};
static const struct fsd_ops read_only = {.lookup = lookup,
                                         .read = read,
                                         .getattr = getattr,
                                         .readdir = readdir,
                                         .retain_node = retain,
                                         .release_node = release};

static uint32_t start(const struct fsd_ops* ops) {
  assert(open_endpoints() == 0 && references() == 0);
  uint32_t client;
  uint32_t end;
  sys_channel_create(0, 0, 0, &client, &end);
  nodes[0].references = 1;
  assert(fsd_server_init(&server, ops, NULL, end, &nodes[0]) == FSD_SUCCESS);
  return client;
}

// Everything is released once clients have gone.
static void finish(uint32_t root) {
  fsd_client_close(root);
  run_server();
  assert(server.active_connections == 0);
  assert(open_endpoints() == 0 && references() == 0);
}

static void expect_open(uint32_t root, const char* path, uint32_t flags,
                        int expected, uint64_t inode) {
  int before = references();
  uint32_t channel;
  struct fsd_attr attr;
  int status = fsd_client_open(root, path, flags, &channel, &attr);
  assert(status == expected);
  if (status == FSD_SUCCESS) {
    assert(attr.inode == inode && references() == before + 1);
    fsd_client_close(channel);
    run_server();
  }
  assert(references() == before);
}

static void test_paths(void) {
  uint32_t root = start(&writable);
  struct fsd_info info;
  assert(fsd_client_info(root, &info) == FSD_SUCCESS);
  assert(strlen(info.label) == FSD_MAX_LABEL_LEN - 1 && info.uuid[15] == 7);
  expect_open(root, "", 0, FSD_SUCCESS, 0);
  expect_open(root, "/", 0, FSD_SUCCESS, 0);
  expect_open(root, "./dir/.", 0, FSD_SUCCESS, 1);
  expect_open(root, "//dir//dir2/file", 0, FSD_SUCCESS, 3);
  expect_open(root, "dir/dir2", FSD_OPEN_DIRECTORY, FSD_SUCCESS, 2);
  expect_open(root, "file", FSD_OPEN_DIRECTORY, FSD_ERR_NOT_DIR, 0);
  expect_open(root, "file/x", 0, FSD_ERR_NOT_DIR, 0);
  expect_open(root, "dir/x/file", 0, FSD_ERR_NOT_FOUND, 0);
  expect_open(root, "dir/dir2/new", FSD_OPEN_CREATE, FSD_SUCCESS, 4);
  expect_open(root, "dir/x/new", FSD_OPEN_CREATE, FSD_ERR_NOT_FOUND, 0);
  expect_open(root, "..", 0, FSD_ERR_ACCESS_DENIED, 0);
  expect_open(root, "dir/../file", 0, FSD_ERR_ACCESS_DENIED, 0);
  char path[1100];
  memset(path, 'a', sizeof(path));
  path[sizeof(path) - 1] = '\0';
  expect_open(root, path, 0, FSD_ERR_NAME_TOO_LONG, 0);
  path[256] = '\0';
  expect_open(root, path, 0, FSD_ERR_NAME_TOO_LONG, 0);
  path[255] = '\0';
  expect_open(root, path, 0, FSD_ERR_NOT_FOUND, 0);

  // A directory's channel only reaches what is below it.
  uint32_t dir;
  assert(fsd_client_open(root, "dir", 0, &dir, NULL) == FSD_SUCCESS);
  expect_open(dir, "/dir2/file", 0, FSD_SUCCESS, 3);
  expect_open(dir, "/file", 0, FSD_ERR_NOT_FOUND, 0);
  expect_open(dir, "../file", 0, FSD_ERR_ACCESS_DENIED, 0);
  // It outlives the one it came from.
  fsd_client_close(root);
  run_server();
  expect_open(dir, "dir2", 0, FSD_SUCCESS, 2);
  finish(dir);
}

static void test_operations(void) {
  uint32_t root = start(&writable);
  uint32_t file;
  assert(fsd_client_open(root, "file", FSD_OPEN_WRITE, &file, NULL) ==
         FSD_SUCCESS);
  static uint8_t data[5000];
  static uint8_t back[5000];
  for (size_t i = 0; i < sizeof(data); ++i) {
    data[i] = (uint8_t)(i * 7 + 1);
  }
  size_t actual;
  assert(fsd_client_write(file, 0, data, 5, &actual) == FSD_SUCCESS);
  assert(actual == 5 && memcmp(written, data, 5) == 0);
  assert(fsd_client_write(file, 0, data, sizeof(data), &actual) == FSD_SUCCESS);
  assert(actual == FSD_MAX_PAYLOAD_LEN && memcmp(written, data, actual) == 0);
  assert(fsd_client_read(file, 0, back, sizeof(back), &actual) == FSD_SUCCESS);
  assert(actual == FSD_MAX_PAYLOAD_LEN && memcmp(back, data, actual) == 0);
  assert(fsd_client_truncate(file, 0) == FSD_SUCCESS && truncations == 1);

  // Only those who asked for it can change a file.
  uint32_t reader;
  assert(fsd_client_open(root, "file", FSD_OPEN_READ, &reader, NULL) ==
         FSD_SUCCESS);
  assert(fsd_client_write(reader, 0, data, 5, &actual) ==
         FSD_ERR_ACCESS_DENIED);
  assert(fsd_client_truncate(reader, 0) == FSD_ERR_ACCESS_DENIED);
  fsd_client_close(reader);
  run_server();
  expect_open(root, "file", FSD_OPEN_TRUNCATE, FSD_ERR_INVALID_ARG, 0);
  expect_open(root, "dir", FSD_OPEN_WRITE, FSD_ERR_IS_DIR, 0);
  expect_open(root, "dir", FSD_OPEN_WRITE | FSD_OPEN_TRUNCATE, FSD_ERR_IS_DIR,
              0);
  assert(truncations == 1);
  expect_open(root, "file", FSD_OPEN_WRITE | FSD_OPEN_TRUNCATE, FSD_SUCCESS, 4);
  assert(truncations == 2);
  struct fsd_dirent entries[20];
  uint64_t cookie = 0;
  assert(fsd_client_readdir(file, &cookie, entries, 1, &actual) ==
         FSD_ERR_NOT_DIR);
  assert(fsd_client_read(root, 0, back, 1, &actual) == FSD_ERR_IS_DIR);
  size_t total = 0;
  do {
    assert(fsd_client_readdir(root, &cookie, entries, 20, &actual) ==
           FSD_SUCCESS);
    for (size_t i = 0; i < actual; ++i) {
      assert(entries[i].inode == total++);
      assert(strlen(entries[i].name) == FSD_MAX_NAME_LEN - 1);
    }
  } while (actual != 0);
  assert(total == 30);

  uint32_t created;
  assert(fsd_client_create(root, "new", FSD_NODE_FILE, &created, NULL) ==
         FSD_SUCCESS);
  assert(fsd_client_write(created, 0, data, 5, &actual) == FSD_SUCCESS);
  fsd_client_close(created);
  assert(fsd_client_create(root, "new", FSD_NODE_FILE, NULL, NULL) ==
         FSD_SUCCESS);
  static const char* const invalid[] = {"", ".", "..", "a/b"};
  for (size_t i = 0; i < 4; ++i) {
    assert(fsd_client_create(root, invalid[i], FSD_NODE_FILE, &created, NULL) ==
               FSD_ERR_INVALID_ARG &&
           fsd_client_unlink(root, invalid[i], FSD_NODE_DIR) ==
               FSD_ERR_INVALID_ARG);
  }
  assert(fsd_client_unlink(root, "dir", FSD_NODE_DIR) == FSD_SUCCESS);
  assert(fsd_client_unlink(root, "dir", FSD_NODE_FILE) == FSD_ERR_IS_DIR);
  assert(fsd_client_unlink(root, "x", FSD_NODE_FILE) == FSD_ERR_NOT_FOUND);
  assert(fsd_client_unlink(file, "dir", FSD_NODE_DIR) == FSD_ERR_NOT_DIR);
  assert(fsd_client_rename(root, "file", "/dir/dir2/new") == FSD_SUCCESS &&
         strcmp(renamed, "0 file 2 new") == 0);
  assert(fsd_client_rename(root, "dir/./dir2/file", "x/") == FSD_SUCCESS &&
         strcmp(renamed, "2 file 0 x") == 0);
  renamed[0] = '\0';
  static const struct {
    const char* path;
    int status;
  } wrong[] = {{"", FSD_ERR_INVALID_ARG},
               {"/", FSD_ERR_INVALID_ARG},
               {"dir/.", FSD_ERR_INVALID_ARG},
               {"dir/..", FSD_ERR_INVALID_ARG},
               {"../file", FSD_ERR_ACCESS_DENIED},
               {"file/x", FSD_ERR_NOT_DIR},
               {"missing/x", FSD_ERR_NOT_FOUND}};
  int before = references();
  for (size_t i = 0; i < sizeof(wrong) / sizeof(wrong[0]); ++i) {
    assert(fsd_client_rename(root, wrong[i].path, "x") == wrong[i].status);
    assert(fsd_client_rename(root, "file", wrong[i].path) == wrong[i].status);
  }
  assert(renamed[0] == '\0' && references() == before);
  assert(fsd_client_rename(file, "a", "b") == FSD_ERR_NOT_DIR);
  assert(fsd_client_sync(file) == FSD_SUCCESS &&
         fsd_client_sync(root) == FSD_SUCCESS && syncs == 2);
  fsd_client_close(file);
  finish(root);

  root = start(&read_only);
  struct fsd_info info;
  assert(fsd_client_info(root, &info) == FSD_ERR_NOT_SUPPORTED);
  assert(fsd_client_rename(root, "file", "x") == FSD_ERR_READ_ONLY);
  assert(fsd_client_sync(root) == FSD_SUCCESS);
  assert(fsd_client_open(root, "file", FSD_OPEN_WRITE, &file, NULL) ==
         FSD_ERR_READ_ONLY);
  assert(fsd_client_open(root, "file", 0, &file, NULL) == FSD_SUCCESS);
  assert(fsd_client_write(file, 0, data, 5, &actual) == FSD_ERR_READ_ONLY);
  assert(fsd_client_create(root, "new", FSD_NODE_FILE, &created, NULL) ==
         FSD_ERR_READ_ONLY);
  assert(fsd_client_unlink(root, "file", FSD_NODE_FILE) == FSD_ERR_READ_ONLY);
  fsd_client_close(file);
  finish(root);
}

static void test_limits(void) {
  uint32_t root = start(&read_only);
  static uint32_t channels[FSD_SERVER_MAX_CONNECTIONS];
  for (size_t i = 0; i < FSD_SERVER_MAX_CONNECTIONS - 1; ++i) {
    assert(fsd_client_open(root, "file", 0, &channels[i], NULL) == FSD_SUCCESS);
  }
  expect_open(root, "file", 0, FSD_ERR_NO_SPACE, 0);
  expect_open(root, "", 0, FSD_ERR_NO_SPACE, 0);
  // Each signal concerns as few of them as possible.
  for (size_t i = 0; i < FSD_SERVER_GROUPS; ++i) {
    assert(server.group_sizes[i] ==
           FSD_SERVER_MAX_CONNECTIONS / FSD_SERVER_GROUPS);
  }
  fsd_client_close(channels[7]);
  run_server();
  assert(fsd_client_open(root, "dir", 0, &channels[7], NULL) == FSD_SUCCESS);
  struct fsd_attr attr;
  assert(fsd_client_stat(channels[7], &attr) == FSD_SUCCESS && attr.inode == 1);

  // A client which never reads its replies is cut off, and others are not.
  struct fsd_msg_header stat = {.version = FSD_PROTOCOL_VERSION,
                                .opcode = FSD_OP_STAT};
  int err = SYS_OK;
  // Several requests at once are all answered.
  for (int i = 0; i < 5; ++i) {
    assert(sys_channel_write(channels[2], &stat, sizeof(stat), NULL, 0) ==
           SYS_OK);
  }
  run_server();
  assert(get(channels[2])->count == 5);
  for (int i = 0; i < 200 && err == SYS_OK; ++i) {
    err = sys_channel_write(channels[0], &stat, sizeof(stat), NULL, 0);
    run_server();
  }
  assert(err == SYS_ERR_PEER_CLOSED);
  // The rest of its replies are thrown away with the channel.
  assert(fsd_client_stat(channels[1], &attr) == FSD_SUCCESS);
  for (size_t i = 0; i < FSD_SERVER_MAX_CONNECTIONS - 1; ++i) {
    fsd_client_close(channels[i]);
  }
  finish(root);
}

// A client can use half of what its parent may, and leaves the rest alone.
static void test_clients(void) {
  static uint32_t files[FSD_SERVER_MAX_CONNECTIONS];
  uint32_t root = start(&read_only);
  uint32_t shell;
  uint32_t program;
  uint32_t inner;
  assert(fsd_client_open(root, "", FSD_OPEN_NEW_CLIENT, &shell, NULL) ==
         FSD_SUCCESS);
  assert(fsd_client_open(shell, "dir", FSD_OPEN_NEW_CLIENT, &program, NULL) ==
         FSD_SUCCESS);
  // Opening directories, or more clients, does not get around the limit.
  assert(fsd_client_open(program, "dir2", 0, &inner, NULL) == FSD_SUCCESS);
  size_t count = 0;
  while (fsd_client_open(count % 2 ? inner : program,
                         count % 2 ? "file" : "dir2/file",
                         count % 64 == 0 ? FSD_OPEN_NEW_CLIENT : 0,
                         &files[count], NULL) == FSD_SUCCESS) {
    ++count;
  }
  assert(count == FSD_SERVER_MAX_CONNECTIONS / 4 - 2);
  expect_open(inner, "file", FSD_OPEN_NEW_CLIENT, FSD_ERR_NO_SPACE, 0);
  uint32_t file;
  assert(fsd_client_open(shell, "file", 0, &file, NULL) == FSD_SUCCESS);
  fsd_client_close(file);
  // It gets them back, even if those which opened the files go first.
  fsd_client_close(program);
  fsd_client_close(inner);
  for (size_t i = 0; i < count; ++i) {
    fsd_client_close(files[i]);
  }
  run_server();
  assert(server.active_connections == 2);
  for (count = 0; fsd_client_open(shell, "file", 0, &files[count], NULL) ==
                  FSD_SUCCESS;) {
    ++count;
  }
  assert(count == FSD_SERVER_MAX_CONNECTIONS / 2 - 1);
  for (size_t i = 0; i < count; ++i) {
    fsd_client_close(files[i]);
  }
  fsd_client_close(shell);
  finish(root);
}

// Send messages which make no sense, with capabilities where none belong.
static void test_random_messages(void) {
  uint32_t root = start(&writable);
  for (int i = 0; i < 200000; ++i) {
    uint32_t channel;
    if (fsd_client_open(root, rand() % 2 ? "file" : "dir", 0, &channel, NULL) !=
        FSD_SUCCESS) {
      assert(false);
    }
    _Alignas(8) uint8_t data[CHANNEL_MAX_MESSAGE_BYTES];
    for (size_t j = 0; j < 64; ++j) {
      data[j] = rand() % 3 ? 0 : (uint8_t)rand();
    }
    memset(data + 64, rand() % 2 ? 'a' : 0, sizeof(data) - 64);
    struct fsd_msg_header* header = (struct fsd_msg_header*)data;
    header->version = rand() % 20 ? FSD_PROTOCOL_VERSION : 2;
    header->opcode = (uint16_t)(rand() % 11);
    size_t size = (size_t)rand() % (rand() % 2 ? 64 : sizeof(data) + 1);
    uint32_t caps[3];
    uint32_t mine[3];
    size_t cap_count = (size_t)rand() % 4;
    for (size_t j = 0; j < cap_count; ++j) {
      sys_channel_create(0, 0, 0, &mine[j], &caps[j]);
    }
    assert(sys_channel_write(channel, data, size, caps, cap_count) == SYS_OK);
    run_server();
    for (size_t j = 0; j < cap_count; ++j) {
      sys_cap_delete(mine[j]);
    }
    fsd_client_close(channel);
    run_server();
    assert(server.active_connections == 1 && open_endpoints() == 2 &&
           references() == 1);
  }
  finish(root);
}

int main(void) {
  test_paths();
  test_operations();
  test_limits();
  test_clients();
  test_random_messages();
  printf("Filesystem library tests passed.\n");
  return 0;
}
