add_executable(hello main.c)
target_link_libraries(hello PRIVATE libprogram libserial libmoss userspace_options userspace_crt)
set_target_properties(hello PROPERTIES SUFFIX .elf
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/userspace")
set_property(TARGET hello APPEND PROPERTY LINK_DEPENDS "${USERSPACE_LINKER_SCRIPT}")
