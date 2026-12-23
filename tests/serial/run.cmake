# Boot and type at the serial port. Run after building with:
#   cmake -DBUILD_DIR=build/riscv64-debug -P tests/serial/run.cmake
find_program(QEMU NAMES qemu-system-riscv64 REQUIRED)
find_program(PYTHON NAMES python3 python REQUIRED)
execute_process(
    COMMAND "${PYTHON}" "${CMAKE_CURRENT_LIST_DIR}/test_serial.py" "${QEMU}" "${BUILD_DIR}"
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
if(NOT result STREQUAL "0")
    message(FATAL_ERROR "Serial port: ${output}")
endif()
message(STATUS "Serial port test passed")
