# Microkernel

A capability-based, preemptive microkernel written in C targeting 64-bit architectures, primarily RISC-V.

## Building

The project uses standard CMake presets.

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

To attach a disk, set `QEMU_DISK` to a raw image. The `run` and `debug` targets use it until it is set to an empty value:

```sh
cmake --preset riscv64-debug -DQEMU_DISK=/path/to/disk.img
```

This starts a shell; type `help` for its commands. It can read files on an ext2 disk, and runs programs from its `/bin` directory. To make a disk from a directory:

```sh
mkdir -p /path/to/directory/bin
cp build/riscv64-debug/userspace/hello.elf /path/to/directory/bin/hello
mke2fs -t ext2 -d /path/to/directory /path/to/disk.img 64M
```

Programs can write to the disk, so keep a copy of images which matter. If the machine stops within about a second of a write, the disk can only be read until it has been checked with `e2fsck -f /path/to/disk.img`.

### Programs with a standard C library

[mlibc](https://github.com/managarm/mlibc) is used to run programs written for POSIX. It is downloaded and built if [Meson](https://mesonbuild.com) 1.3 or newer, Ninja and Git are installed, and left out otherwise. The port is in `ports/mlibc`, and `userspace/tests/mlibctest` shows how to build a program with it.

The Lua interpreter is built with it, as `userspace/lua.elf`. Copy that to `/bin/lua` on a disk, then type `lua` for a prompt or `lua script.lua` to run a script.

There is no `fork` or dynamic linking yet. Files can be written, but their permissions and dates cannot be set. The date is in UTC, and comes from the real-time clock of the machine.
