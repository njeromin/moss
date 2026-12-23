add_library(libservices STATIC
    src/clock.c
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
    libmoss
    userspace_options
    common
)
