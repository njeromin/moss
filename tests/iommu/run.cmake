find_program(QEMU NAMES qemu-system-riscv64 REQUIRED)
execute_process(
    COMMAND "${QEMU}" -machine virt,iommu-sys=on
        -device iommu-testdev,addr=01.0
        -cpu rv64,ssdbltrp=true,smdbltrp=true,zicfilp=true
        -m 128M -smp 1 -bios default -kernel "${TEST_ELF}" -nographic
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE errors
    TIMEOUT 20)
if(NOT result STREQUAL "0" OR NOT output MATCHES "All IOMMU tests passed[.]")
    message(FATAL_ERROR "IOMMU tests failed (${result}):\n${output}\n${errors}")
endif()
message(STATUS "IOMMU tests passed")
