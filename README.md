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
