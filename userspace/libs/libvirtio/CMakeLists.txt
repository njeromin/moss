add_library(libvirtio STATIC
    src/pci.c
)

target_include_directories(libvirtio PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(libvirtio PUBLIC
    libpci
    libmoss
    userspace_options
)
