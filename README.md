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

If `root=` is missing or there is no such disk, the system starts without a root directory. Disks which are not in `/etc/namespace` appear as `/mnt/disk1` and so on. `mke2fs -L` or `e2label` give a disk a label
