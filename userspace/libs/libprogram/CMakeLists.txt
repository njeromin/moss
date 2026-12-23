add_library(libprogram STATIC
    src/console.c
    src/program.c
)

target_include_directories(libprogram PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(libprogram PUBLIC
    libnamespace
    libmoss
    userspace_options
    common
)
