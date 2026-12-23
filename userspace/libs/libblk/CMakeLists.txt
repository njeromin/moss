add_library(libblk STATIC
    src/client.c
)

target_include_directories(libblk PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(libblk PUBLIC
    libmoss
    userspace_options
    common
)
