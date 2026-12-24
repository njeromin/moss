# Boot the real kernel with systemtest in the place of initd, checking that its tests
# pass and that pcid finds known devices. The kernel does not shut down, so QEMU is stopped by the
# timeout. Run after building with:
#   cmake -DBUILD_DIR=build/riscv64-debug -P tests/boot/run.cmake
find_program(QEMU NAMES qemu-system-riscv64 REQUIRED)
find_program(PYTHON NAMES python3 python REQUIRED)
set(TEST_DISK "${CMAKE_CURRENT_LIST_DIR}/test_disk.py")

function(test_disk mode image)
    execute_process(COMMAND "${PYTHON}" "${TEST_DISK}" "${mode}" "${image}"
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
    if(NOT result STREQUAL "0")
        message(FATAL_ERROR "Test disk (${mode}): ${output}")
    endif()
endfunction()

# One CPU keeps every timeout on the same list; two make threads run in parallel.
foreach(cpu_count IN ITEMS 1 2)
    set(writable "${BUILD_DIR}/test-disk-${cpu_count}.img")
    set(read_only "${BUILD_DIR}/test-disk-${cpu_count}-ro.img")
    test_disk(create "${writable}")
    set(large_blocks "${BUILD_DIR}/test-disk-${cpu_count}-4k.img")
    test_disk(create "${read_only}")
    test_disk(create "${large_blocks}")
    execute_process(
        COMMAND "${QEMU}" -machine virt,iommu-sys=on
            -device iommu-testdev,addr=01.0 -device edu,addr=02.0
            -drive "if=none,id=rw,format=raw,file=${writable}"
            -device virtio-blk-pci,addr=03.0,drive=rw,iommu_platform=on,disable-legacy=on
            -drive "if=none,id=ro,format=raw,readonly=on,file=${read_only}"
            -device virtio-blk-pci,addr=04.0,drive=ro,iommu_platform=on,disable-legacy=on
            # Without iommu_platform the device ignores the IOMMU.
            -drive if=none,id=bypass,driver=null-co,size=1M
            -device virtio-blk-pci,addr=05.0,drive=bypass
            -drive "if=none,id=blocks,format=raw,file=${large_blocks}"
            -device virtio-blk-pci,addr=06.0,drive=blocks,iommu_platform=on,disable-legacy=on,logical_block_size=4096,physical_block_size=4096
            -cpu rv64,ssdbltrp=true,smdbltrp=true,zicfilp=true
            -m 1G -smp ${cpu_count} -bios default -kernel "${BUILD_DIR}/kernel.elf"
            -initrd "${BUILD_DIR}/initramfs-test.cpio" -nographic
        OUTPUT_VARIABLE output ERROR_VARIABLE errors
        TIMEOUT 8)
    foreach(expected
            "systemtest: self test passed"
            "systemtest: memory test passed"
            "systemtest: IPC test passed"
            "systemtest: affinity test passed"
            "systemtest: floating-point test passed"
            "systemtest: futex test passed"
            "systemtest: malloc test passed"
            "systemtest: limits test passed"
            "systemtest: device range test passed"
            "systemtest: program test passed"
            "systemtest: process test passed"
            "systemtest: clock test passed"
            "systemtest: DMA lifetime test passed"
            "systemtest: DMA device test passed"
            "systemtest: interrupt ownership test passed"
            "systemtest: interrupt delivery test passed"
            "pcid: 00:00[.]0 1b36:0008 class 060000"
            "pcid: 00:01[.]0 1b36:0005 class 00ff00"
            "pcid: 00:01[.]0 bar 0 at 0x40000000, 4 KiB"
            "pcid: 00:02[.]0 interrupt line 34"
            "pcid: found 7 functions"
            "systemtest: writable disk test passed with 512-byte blocks"
            "systemtest: writable disk test passed with 4096-byte blocks"
            "systemtest: read-only disk test passed with 512-byte blocks"
            "virtioblkd: disk is not supported, or would bypass the IOMMU"
            "systemtest: disk is not available"
            "systemtest: finished")
        if(NOT output MATCHES "${expected}")
            message(FATAL_ERROR "Missing \"${expected}\" with ${cpu_count} CPUs:\n${output}\n${errors}")
        endif()
    endforeach()
    test_disk(check "${writable}")
    test_disk(check "${large_blocks}")
    test_disk(check-unchanged "${read_only}")
endforeach()
message(STATUS "Boot test passed")
