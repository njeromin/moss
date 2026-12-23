# The Lua interpreter, https://www.lua.org. Copy lua.elf to /bin/lua on a disk.
if(NOT TARGET mlibc)
    return()
endif()

set(names
    lapi lauxlib lbaselib lcode lcorolib lctype ldblib ldebug ldo ldump lfunc lgc linit
    liolib llex lmathlib lmem loadlib lobject lopcodes loslib lparser lstate lstring
    lstrlib ltable ltablib ltm lua lundump lutf8lib lvm lzio)
set(source_directory "${CMAKE_CURRENT_BINARY_DIR}/lua-5.5.1")
list(TRANSFORM names PREPEND "${source_directory}/src/" OUTPUT_VARIABLE sources)
list(TRANSFORM sources APPEND ".c")

include(ExternalProject)
ExternalProject_Add(lua_source
    URL https://www.lua.org/ftp/lua-5.5.1.tar.gz
    URL_HASH SHA256=1c4b4068d67061f2a2231ad2b5422e77acea1487ea9890f6320af614f4373dce
    SOURCE_DIR "${source_directory}"
    CONFIGURE_COMMAND "" BUILD_COMMAND "" INSTALL_COMMAND ""
    BUILD_BYPRODUCTS ${sources})

add_executable(lua ${sources})
add_dependencies(lua lua_source)
target_link_libraries(lua PRIVATE mlibc)
set(config "${CMAKE_CURRENT_SOURCE_DIR}/config.h")
# Always optimised, as its stack use is only reasonable then.
target_compile_options(lua PRIVATE -O2 -include "${config}")
set_source_files_properties(${sources} PROPERTIES OBJECT_DEPENDS "${config}")
set_target_properties(lua PROPERTIES SUFFIX .elf
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/userspace")
