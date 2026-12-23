add_executable(pcid main.c bars.c drivers.c)
target_link_libraries(pcid PRIVATE libprogram libpci libmoss userspace_options userspace_crt)
set_target_properties(pcid PROPERTIES SUFFIX .elf
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/userspace")
set_property(TARGET pcid APPEND PROPERTY LINK_DEPENDS "${USERSPACE_LINKER_SCRIPT}")
