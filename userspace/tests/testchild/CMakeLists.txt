add_executable(testchild main.c)
target_link_libraries(testchild PRIVATE libmoss userspace_options userspace_crt)
set_target_properties(testchild PROPERTIES SUFFIX .elf
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/userspace")
set_property(TARGET testchild APPEND PROPERTY LINK_DEPENDS "${USERSPACE_LINKER_SCRIPT}")
