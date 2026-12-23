add_library(libfsd STATIC
    src/server.c
    src/client.c
    src/cache.c
)

target_include_directories(libfsd PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(libfsd PUBLIC
    libblk
    libmoss
    userspace_options
    common
)
