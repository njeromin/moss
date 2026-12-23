add_executable(goldfishrtcd main.c)
target_link_libraries(goldfishrtcd PRIVATE libservices libmoss userspace_options userspace_crt)
set_target_properties(goldfishrtcd PROPERTIES SUFFIX .elf
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/userspace")
set_property(TARGET goldfishrtcd APPEND PROPERTY LINK_DEPENDS "${USERSPACE_LINKER_SCRIPT}")
