add_executable(initd main.c affinity_test.c blk_test.c dma_test.c filesystem.c fs_test.c ipc_test.c irq_test.c limits_test.c malloc_test.c memory_test.c process_test.c program_test.c self_test.c test_device.c)
target_link_libraries(initd PRIVATE libblk libfsd libpci libprogram libc userspace_options userspace_crt)
set_target_properties(initd PROPERTIES SUFFIX .elf
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/userspace")
set_property(TARGET initd APPEND PROPERTY LINK_DEPENDS "${USERSPACE_LINKER_SCRIPT}")
