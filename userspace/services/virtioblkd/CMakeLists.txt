add_executable(virtioblkd main.c disk.c virtio_pci.c)
target_link_libraries(virtioblkd PRIVATE libblk libpci libmoss userspace_options userspace_crt)
set_target_properties(virtioblkd PROPERTIES SUFFIX .elf
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/userspace")
set_property(TARGET virtioblkd APPEND PROPERTY LINK_DEPENDS "${USERSPACE_LINKER_SCRIPT}")
