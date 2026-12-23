add_executable(partd main.c table.c)
target_link_libraries(partd PRIVATE libblk libmoss userspace_options userspace_crt)
set_target_properties(partd PROPERTIES SUFFIX .elf
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/userspace")
set_property(TARGET partd APPEND PROPERTY LINK_DEPENDS "${USERSPACE_LINKER_SCRIPT}")
