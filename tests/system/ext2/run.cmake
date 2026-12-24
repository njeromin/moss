# Boot with ext2 disks, and check that systemtest reads the same files from them as they
# were made from. The kernel does not shut down, so QEMU is stopped by the timeout.
# Needs mke2fs, debugfs and e2fsck. Run after building with:
#   cmake -DBUILD_DIR=build/riscv64-debug -P tests/ext2/run.cmake
find_program(QEMU NAMES qemu-system-riscv64 REQUIRED)
find_program(PYTHON NAMES python3 python REQUIRED)
set(TEST_IMAGE "${CMAKE_CURRENT_LIST_DIR}/../../ext2/test_image.py")
set(images "${BUILD_DIR}/ext2-test")

function(test_image)
    execute_process(COMMAND "${PYTHON}" "${TEST_IMAGE}" ${ARGN}
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
    if(NOT result STREQUAL "0")
        message(FATAL_ERROR "Test images (${ARGN}): ${output}")
    endif()
endfunction()

file(REMOVE_RECURSE "${images}")
file(MAKE_DIRECTORY "${images}")
test_image(create "${images}")

# Boot with the named images. Devices whose slots are four apart share an interrupt
# line, which only one driver can have, so there are at most four.
function(boot initramfs cpu_count log)
    set(devices)
    set(slot 3)
    foreach(name IN LISTS ARGN)
        set(blocks)
        if(name STREQUAL "4k")
            set(blocks ",logical_block_size=4096,physical_block_size=4096")
        endif()
        list(APPEND devices
            -drive "if=none,id=disk${slot},format=raw,readonly=on,file=${images}/${name}.img"
            -device "virtio-blk-pci,addr=0${slot}.0,drive=disk${slot},iommu_platform=on,disable-legacy=on${blocks}")
        math(EXPR slot "${slot} + 1")
    endforeach()
    execute_process(
        COMMAND "${QEMU}" -machine virt,iommu-sys=on ${devices}
            -cpu rv64,ssdbltrp=true,smdbltrp=true,zicfilp=true
            -m 1G -smp ${cpu_count} -bios default -kernel "${BUILD_DIR}/kernel.elf"
            -initrd "${BUILD_DIR}/${initramfs}.cpio" -nographic
        OUTPUT_FILE "${log}" ERROR_FILE "${log}.errors"
        TIMEOUT 10)
endfunction()

function(expect log text count)
    file(READ "${log}" output)
    string(REGEX MATCHALL "${text}" found "${output}")
    list(LENGTH found found_count)
    if(NOT found_count EQUAL count)
        message(FATAL_ERROR "Found \"${text}\" ${found_count} times, not ${count}, in ${log}")
    endif()
endfunction()

foreach(cpu_count IN ITEMS 1 2)
    set(log "${images}/boot-${cpu_count}.log")
    boot(initramfs-test ${cpu_count} "${log}" 1k 2k 4k)
    expect("${log}" "systemtest: filesystem test passed" 3)
    test_image(check "${images}" "${log}")
endforeach()

set(log "${images}/boot-unsupported.log")
boot(initramfs-test 2 "${log}" ext4 blank 1k)
expect("${log}" "ext2d: filesystem uses unsupported features" 1)
expect("${log}" "ext2d: disk has no ext2 filesystem" 1)
expect("${log}" "systemtest: filesystem test passed" 1)

# The real initd starts a shell even if a disk cannot be used.
set(log "${images}/boot-initd.log")
boot(initramfs 2 "${log}" 1k blank ext4)
expect("${log}" "initd: disk has no known filesystem" 1)
expect("${log}" "ext2d: disk has no ext2 filesystem" 0)
expect("${log}" "ext2d: filesystem uses unsupported features" 1)
expect("${log}" "ext2d: mounted" 1)
expect("${log}" "Type help for a list of commands" 1)
expect("${log}" "crashed" 0)
message(STATUS "ext2 test passed")
