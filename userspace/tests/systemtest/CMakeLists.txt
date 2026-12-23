add_executable(systemtest main.c affinity_test.c blk_test.c clock_test.c device_range_test.c dma_test.c fp_registers.S fp_test.c fs_test.c futex_test.c ipc_test.c irq_test.c limits_test.c malloc_test.c memory_test.c process_test.c program_test.c self_test.c test_device.c)
target_link_libraries(systemtest PRIVATE libservices libblk libfsd libpci libprogram libserial libmoss userspace_options userspace_crt)
set_target_properties(systemtest PROPERTIES SUFFIX .elf
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/userspace")
set_property(TARGET systemtest APPEND PROPERTY LINK_DEPENDS "${USERSPACE_LINKER_SCRIPT}")
