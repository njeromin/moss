# Microkernel

A capability-based, preemptive microkernel written in C targeting 64-bit architectures, primarily RISC-V.

## Building

The project uses CMake presets for building.

```sh
cmake --preset riscv64-debug
cmake --build --preset riscv64-debug
```

## Running

### QEMU

Run the kernel and bundled initramfs directly using the preconfigured CMake target:

```sh
cmake --build --preset riscv64-debug --target run
```

This starts a shell, type `help` for its commands. It runs programs from the `/bin` directory of an ext2 disk.

The `run` and `debug` targets use `disk.img` in the build directory. It is made the first time, with the files in `userspace/disk`, and its programs are updated each time. Everything else that is written to it is kept, until the image is deleted. This needs `mke2fs`, `e2fsck` and `debugfs`.

To use another disk, set `QEMU_DISK` to a raw image, or to `none`. An empty value goes back to `disk.img` in the build directory:

```sh
cmake --preset riscv64-debug -DQEMU_DISK=/path/to/disk.img
```

`QEMU_EXTRA_DISK` adds a second disk in the same way.

The boot arguments say which disk is the root, with its label or UUID. The `run` and `debug` targets use `root=label:moss_root`, which is the label of the build's `disk.img`, unless `QEMU_BOOT_ARGS` is set. `/etc/namespace` on the root says where programs see the others:

```
# Path         What is there
/home          label:home
"/mnt/my usb"  uuid:01234567-89ab-cdef-0123-456789abcdef
```

To use another root:

```sh
cmake --preset riscv64-debug -DQEMU_BOOT_ARGS=root=label:home
```

If `root=` is missing or there is no such disk, the system starts without a root directory. Disks which are not in `/etc/namespace` appear as `/mnt/disk1` and so on. `mke2fs -L` or `e2label` give a disk a label.

To make a disk from a directory:

```sh
mke2fs -t ext2 -L moss_root -d /path/to/directory /path/to/disk.img 64M
```

Programs can write to the disk, so keep a copy of images which matter. If the machine stops within about a second of a write, the disk can only be read until it has been checked with `e2fsck -f /path/to/disk.img`. That is done for the build's `disk.img` each time.

### Programs with a standard C library

[mlibc](https://github.com/managarm/mlibc) is used to run programs written for POSIX. It is downloaded and built if [Meson](https://mesonbuild.com) 1.3 or newer, Ninja and Git are installed, and left out otherwise. The port is in `ports/mlibc`, and `userspace/tests/mlibctest` shows how to build a program with it.

The Lua interpreter is built with it, and is on the build's `disk.img`. Type `lua` for a prompt or `lua script.lua` to run a script. For other disks, copy `userspace/lua.elf` to `/bin/lua`.

There is no `fork` or dynamic linking yet. Files can be written, but their permissions and dates cannot be set. The date is in UTC, and comes from the real-time clock of the machine.
