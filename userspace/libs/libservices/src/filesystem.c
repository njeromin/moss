#include <services/filesystem.h>

#include <string.h>
#include <syscall.h>
#include <vm.h>
#include <blk/client.h>
#include <fsd/daemon.h>
#include <program/program.h>

// ext2d uses about 400 KiB with one client.
#define DRIVER_MEMORY_RESERVED (1024 * 1024)
#define DRIVER_MEMORY_LIMIT (16 * 1024 * 1024)

// Enough for the table below. Disks with larger blocks are not supported.
#define START_SIZE FRAME_SIZE

static const char* identify(const uint8_t* start) {
  static const struct {
    size_t offset;
    const char* magic;
    size_t size;
    const char* driver;
  } filesystems[] = {
      // Also ext3 and ext4, which ext2d can tell apart.
      {1024 + 56, "\x53\xef", 2, "ext2d"},
      {82, "FAT32   ", 8, "fatd"},
  };

  for (size_t i = 0; i < sizeof(filesystems) / sizeof(filesystems[0]); ++i) {
    if (memcmp(start + filesystems[i].offset, filesystems[i].magic,
               filesystems[i].size) == 0) {
      return filesystems[i].driver;
    }
  }
  return NULL;
}

// Read the start of a disk through a frame, which is mapped here.
static int read_start(uint32_t disk, uint32_t frame) {
  struct blk_info info;
  uint32_t buffer;
  int status = blk_get_info(disk, &info);
  if (status == BLK_OK && (info.sectors < START_SIZE / BLK_SECTOR_SIZE ||
                           START_SIZE % info.block_size != 0)) {
    return BLK_OK;  // The frame is still zero, so nothing is found.
  }
  if (status == BLK_OK) {
    status = blk_attach(disk, frame, true, &buffer);
  }
  if (status != BLK_OK) {
    return status;
  }
  uint32_t step =
      info.max_transfer < START_SIZE ? info.max_transfer : START_SIZE;
  for (uint32_t done = 0; status == BLK_OK && done < START_SIZE;) {
    uint32_t length = START_SIZE - done < step ? START_SIZE - done : step;
    status = blk_read(disk, done / BLK_SECTOR_SIZE, buffer, done, length);
    done += length;
  }
  // The program starts with all of the buffers.
  int detach_status = blk_detach(disk, buffer);
  return status == BLK_OK ? detach_status : status;
}

int filesystem_find(uint32_t disk, const char** driver) {
  uint32_t frame;
  void* start;
  *driver = NULL;
  if (sys_frame_alloc(START_SIZE / FRAME_SIZE, CAP_SLOT_ANY, &frame) !=
      SYS_OK) {
    return BLK_ERR_NO_RESOURCES;
  }
  int status = BLK_ERR_NO_RESOURCES;
  if (vm_map(frame, 0, MAP_TO_END, PROT_READ, &start) == SYS_OK) {
    status = read_start(disk, frame);
    if (status == BLK_OK) {
      *driver = identify(start);
    }
    vm_unmap(start, START_SIZE);
  }
  sys_cap_delete(frame);
  return status;
}

// Takes over both channels, even if it fails.
static int start(uint32_t disk, uint32_t root, uint32_t clock,
                 const struct cpio_file* driver) {
  struct program program;
  int err = program_load(driver->data, driver->size, DRIVER_MEMORY_RESERVED,
                         DRIVER_MEMORY_LIMIT, &program);
  if (err != SYS_OK) {
    sys_cap_delete(disk);
    sys_cap_delete(root);
    return err;
  }
  int disk_err = program_give(&program, disk, FSD_DAEMON_SLOT_DISK);
  int root_err = program_give(&program, root, FSD_DAEMON_SLOT_ROOT);
  err = disk_err != SYS_OK ? disk_err : root_err;
  if (err == SYS_OK && clock != CAP_SLOT_NULL) {
    err = sys_cap_copy(clock, program.cnode, FSD_DAEMON_SLOT_CLOCK,
                       CAP_RIGHT_READ, NULL);
  }
  if (err != SYS_OK) {
    program_destroy(&program);
    return err;
  }
  return program_start(&program);
}

int filesystem_start(uint32_t disk, uint32_t clock,
                     const struct cpio_file* driver, uint32_t* root) {
  uint32_t root_end;
  int err = sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, root, &root_end);
  if (err != SYS_OK) {
    sys_cap_delete(disk);
    return err;
  }
  err = start(disk, root_end, clock, driver);
  if (err != SYS_OK) {
    sys_cap_delete(*root);
  }
  return err;
}
