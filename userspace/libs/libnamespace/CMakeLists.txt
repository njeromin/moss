add_library(libnamespace STATIC
    src/config.c
    src/files.c
    src/namespace.c
)

target_include_directories(libnamespace PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(libnamespace PUBLIC
    libfsd
    libmoss
    userspace_options
    common
)
