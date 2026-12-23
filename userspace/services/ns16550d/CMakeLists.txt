add_executable(ns16550d main.c uart.c)
target_link_libraries(ns16550d PRIVATE libserial libmoss userspace_options userspace_crt)
set_target_properties(ns16550d PROPERTIES SUFFIX .elf
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/userspace")
set_property(TARGET ns16550d APPEND PROPERTY LINK_DEPENDS "${USERSPACE_LINKER_SCRIPT}")
