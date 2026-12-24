# Everything is run with ctest, or built and run with the check target.
#
#   tests/host     unit tests built and run on the host, from the headers of the tests
#   tests/system   boot QEMU and check what happens; they need the kernel and initramfs
#   tests/memory   kernel tests for paging, which boot QEMU without the real kernel
#   tests/iommu    kernel tests for the IOMMU, the same way
#
# The tests of a component are in a directory named for it, like tests/ext2.
add_subdirectory(host)

if(OS_ARCH STREQUAL "riscv64")
    add_subdirectory(memory)
    add_subdirectory(iommu)

    # These boot QEMU, so they run one at a time unless ctest is given -j.
    add_test(NAME paging COMMAND "${CMAKE_COMMAND}"
        "-DTEST_ELF=${PROJECT_BINARY_DIR}/paging_tests.elf"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/memory/run.cmake")
    add_test(NAME iommu COMMAND "${CMAKE_COMMAND}"
        "-DTEST_ELF=${PROJECT_BINARY_DIR}/iommu_tests.elf"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/iommu/run.cmake")
    add_test(NAME system_smp COMMAND "${CMAKE_COMMAND}"
        "-DKERNEL_ELF=${PROJECT_BINARY_DIR}/kernel.elf"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/system/smp/run.cmake")
    set(system_tests system_smp)
    foreach(name IN ITEMS boot ext2 serial shell)
        add_test(NAME system_${name} COMMAND "${CMAKE_COMMAND}"
            "-DBUILD_DIR=${PROJECT_BINARY_DIR}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/system/${name}/run.cmake")
        list(APPEND system_tests system_${name})
    endforeach()
    set_tests_properties(paging iommu ${system_tests} PROPERTIES TIMEOUT 600)

    add_custom_target(check
        COMMAND "${CMAKE_CTEST_COMMAND}" --output-on-failure
        WORKING_DIRECTORY "${PROJECT_BINARY_DIR}"
        DEPENDS kernel initramfs paging_tests iommu_tests
        USES_TERMINAL
        VERBATIM)
endif()

option(OS_BUILD_CHECKS "Build a freestanding C/assembly toolchain check" OFF)
if(OS_BUILD_CHECKS)
    add_subdirectory(build)
endif()
