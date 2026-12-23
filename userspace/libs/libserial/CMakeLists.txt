add_library(libserial STATIC
    src/client.c
)

target_include_directories(libserial PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(libserial PUBLIC
    libmoss
    userspace_options
    common
)
