add_executable(virtiorngd main.c)
target_link_libraries(virtiorngd PRIVATE librng libvirtio libpci libmoss userspace_options userspace_crt)
set_target_properties(virtiorngd PROPERTIES SUFFIX .elf
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/userspace")
set_property(TARGET virtiorngd APPEND PROPERTY LINK_DEPENDS "${USERSPACE_LINKER_SCRIPT}")
