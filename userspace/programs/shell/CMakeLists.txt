add_executable(shell main.c commands.c console.c line.c run.c text.c)
target_link_libraries(shell PRIVATE libfsd libprogram librng libserial libmoss userspace_options userspace_crt)
set_target_properties(shell PROPERTIES SUFFIX .elf
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/userspace")
set_property(TARGET shell APPEND PROPERTY LINK_DEPENDS "${USERSPACE_LINKER_SCRIPT}")
