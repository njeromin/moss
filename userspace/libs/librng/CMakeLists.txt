add_library(librng STATIC
    src/client.c
)

target_include_directories(librng PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(librng PUBLIC
    libmoss
    userspace_options
    common
)
