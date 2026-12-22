# Boot the real kernel and initramfs, checking that initd starts pcid and that it
# finds a known device. The kernel does not shut down, so QEMU is stopped by the
# timeout. Run after building with:
#   cmake -DBUILD_DIR=build/riscv64-debug -P tests/boot/run.cmake
find_program(QEMU NAMES qemu-system-riscv64 REQUIRED)
# One CPU keeps every timeout on the same list; two make threads run in parallel.
foreach(cpu_count IN ITEMS 1 2)
    execute_process(
        COMMAND "${QEMU}" -machine virt,iommu-sys=on
            -device iommu-testdev,addr=01.0 -device edu,addr=02.0
            -cpu rv64,ssdbltrp=true,smdbltrp=true,zicfilp=true
            -m 1G -smp ${cpu_count} -bios default -kernel "${BUILD_DIR}/kernel.elf"
            -initrd "${BUILD_DIR}/initramfs.cpio" -nographic
        OUTPUT_VARIABLE output ERROR_VARIABLE errors
        TIMEOUT 8)
    foreach(expected
            "initd: self test passed"
            "initd: memory test passed"
            "initd: IPC test passed"
            "initd: program test passed"
            "initd: DMA lifetime test passed"
            "initd: DMA device test passed"
            "initd: interrupt ownership test passed"
            "initd: interrupt delivery test passed"
            "pcid: 00:00[.]0 1b36:0008 class 060000"
            "pcid: 00:01[.]0 1b36:0005 class 00ff00"
            "pcid: 00:01[.]0 bar 0 at 0x40000000, 4 KiB"
            "pcid: 00:02[.]0 interrupt line 34"
            "pcid: found 3 functions")
        if(NOT output MATCHES "${expected}")
            message(FATAL_ERROR "Missing \"${expected}\" with ${cpu_count} CPUs:\n${output}\n${errors}")
        endif()
    endforeach()
endforeach()
message(STATUS "Boot test passed")
