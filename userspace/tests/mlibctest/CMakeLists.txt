add_executable(mlibctest main.c threads.c)
target_link_libraries(mlibctest PRIVATE mlibc)
target_compile_options(mlibctest PRIVATE -Wall -Wextra)
set_target_properties(mlibctest PROPERTIES SUFFIX .elf
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/userspace")
