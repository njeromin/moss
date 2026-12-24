# mlibc is a C library with most of POSIX, for programs which are not part of this
# system. It is built with its own build system, Meson, and installed in the sysroot.
# Link programs with the mlibc target. Those must not use libmoss, which uses
# another ABI without floating point.
if(MESON AND NOT EXISTS "${MESON}")
    unset(MESON CACHE)
endif()
find_program(MESON meson)
find_program(NINJA NAMES ninja ninja-build)
find_program(GIT git)
find_program(CLANGXX NAMES clang++)
find_program(LLVM_AR llvm-ar)
find_program(LLVM_RANLIB llvm-ranlib)
find_program(LLVM_STRIP llvm-strip)
foreach(tool IN ITEMS MESON NINJA GIT CLANGXX LLVM_AR LLVM_RANLIB LLVM_STRIP)
    if(NOT ${tool})
        message(STATUS "Not building mlibc and its programs, which need ${tool}")
        return()
    endif()
endforeach()
if(NOT OS_ARCH STREQUAL "riscv64")
    message(STATUS "Not building mlibc, which has only been ported to riscv64")
    return()
endif()

# The kernel requires landing pads of all programs.
set(target_flags
    --target=riscv64-unknown-elf
    -march=rv64gc_zicfilp1p0 -menable-experimental-extensions -mabi=lp64d
    -fcf-protection=branch -mcf-branch-label-scheme=unlabeled
    -mcmodel=medany -mno-relax -fno-pic -fno-pie)
set(system_includes
    "${PROJECT_SOURCE_DIR}/common/include"
    "${PROJECT_SOURCE_DIR}/userspace/libs/libsyscall/include"
    "${PROJECT_SOURCE_DIR}/userspace/libs/libfsd/include"
    "${PROJECT_SOURCE_DIR}/userspace/libs/libnamespace/include"
    "${PROJECT_SOURCE_DIR}/userspace/libs/libprogram/include"
    "${PROJECT_SOURCE_DIR}/userspace/libs/librng/include"
    "${PROJECT_SOURCE_DIR}/userspace/libs/libserial/include")

set(command_flags ${target_flags})
foreach(directory IN LISTS system_includes)
    list(APPEND command_flags -isystem "${directory}")
endforeach()
list(JOIN command_flags "', '" command_flags)
set(MLIBC_C_COMMAND "'${CMAKE_C_COMPILER}', '${command_flags}'")
# mlibc expects this in C++, where most systems define it.
set(MLIBC_CXX_COMMAND "'${CLANGXX}', '${command_flags}', '-D_GNU_SOURCE'")
set(cross_file "${CMAKE_CURRENT_BINARY_DIR}/cross.ini")
configure_file(cross.ini.in "${cross_file}" @ONLY)

set(build_directory "${CMAKE_CURRENT_BINARY_DIR}/build")
set(sysroot "${PROJECT_BINARY_DIR}/sysroot")
set(mlibc_libraries "${sysroot}/lib/libc.a" "${sysroot}/lib/libfreestanding-lgrt.a")

include(ExternalProject)
ExternalProject_Add(mlibc_build
    GIT_REPOSITORY https://github.com/managarm/mlibc.git
    GIT_TAG b7d007fab2cce2ce02497b716ea1b61dedefcfce
    UPDATE_DISCONNECTED ON
    BUILD_IN_SOURCE ON
    # The patch step does not run again when the patch changes.
    CONFIGURE_COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_SOURCE_DIR}/prepare.cmake"
    COMMAND "${CMAKE_COMMAND}" -E rm -rf "${build_directory}"
    COMMAND "${MESON}" setup --cross-file "${cross_file}" --prefix "${sysroot}"
        --libdir lib --buildtype release -Ddefault_library=static
        -Duse_freestnd_hdrs=enabled -Dlibgcc_dependency=disabled
        "${build_directory}" <SOURCE_DIR>
    BUILD_COMMAND "${NINJA}" -C "${build_directory}"
    # Changes to the sysdeps are only seen by asking Ninja.
    BUILD_ALWAYS ON
    INSTALL_COMMAND "${MESON}" install -C "${build_directory}" --no-rebuild --only-changed --quiet
    INSTALL_BYPRODUCTS ${mlibc_libraries}
    LOG_CONFIGURE ON LOG_INSTALL ON LOG_OUTPUT_ON_FAILURE ON)
ExternalProject_Add_StepDependencies(mlibc_build configure "${cross_file}"
    "${CMAKE_CURRENT_SOURCE_DIR}/mlibc.patch" "${CMAKE_CURRENT_SOURCE_DIR}/prepare.cmake")

# What the sysdeps use to talk to the system, built for the ABI of mlibc.
set(userspace "${PROJECT_SOURCE_DIR}/userspace")
add_library(mlibc_system STATIC
    "${PROJECT_SOURCE_DIR}/common/memory.c"
    "${userspace}/libs/libmoss/src/vm.c"
    "${userspace}/libs/libfsd/src/client.c"
    "${userspace}/libs/libnamespace/src/files.c"
    "${userspace}/libs/libnamespace/src/namespace.c"
    "${userspace}/libs/libprogram/src/console.c"
    "${userspace}/libs/libprogram/src/program.c"
    "${userspace}/libs/librng/src/client.c"
    "${userspace}/libs/libserial/src/client.c")
target_include_directories(mlibc_system PRIVATE
    ${system_includes} "${userspace}/libs/libmoss/include")
target_compile_options(mlibc_system PRIVATE
    ${target_flags} -ffreestanding -nostdlibinc -Wall -Wextra)

add_library(mlibc_crt OBJECT sysdeps/riscv64/crt1.S)
target_compile_options(mlibc_crt PRIVATE ${target_flags})

add_library(mlibc INTERFACE)
add_dependencies(mlibc mlibc_build)
target_compile_options(mlibc INTERFACE
    ${target_flags} -nostdlibinc -isystem "${sysroot}/include")
# The linker's own layout has what a static mlibc needs, such as thread-local storage
# and the ELF header in memory.
target_link_options(mlibc INTERFACE
    ${target_flags} -nostdlib -static -fuse-ld=lld "LINKER:--no-relax,--gc-sections,--build-id=none")
target_link_libraries(mlibc INTERFACE
    $<TARGET_OBJECTS:mlibc_crt>
    -Wl,--start-group ${mlibc_libraries} mlibc_system -Wl,--end-group)
set_property(TARGET mlibc PROPERTY INTERFACE_LINK_DEPENDS ${mlibc_libraries})
