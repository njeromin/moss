add_executable(virtioconsoled main.c)
target_link_libraries(virtioconsoled PRIVATE libvirtio libpci libserial libmoss userspace_options userspace_crt)
set_target_properties(virtioconsoled PROPERTIES SUFFIX .elf
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/userspace")
set_property(TARGET virtioconsoled APPEND PROPERTY LINK_DEPENDS "${USERSPACE_LINKER_SCRIPT}")
