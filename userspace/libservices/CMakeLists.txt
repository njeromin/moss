add_library(libservices STATIC
    src/filesystem.c
    src/pci.c
    src/serial.c
)

target_include_directories(libservices PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(libservices PUBLIC
    libfsd
    libpci
    libprogram
    libserial
    libc
    userspace_options
    common
)
