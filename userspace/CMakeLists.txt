add_library(userspace_options INTERFACE)
target_compile_features(userspace_options INTERFACE c_std_11)
target_compile_options(userspace_options INTERFACE
    -ffreestanding -fno-pic -fno-pie -nostdlibinc
    "$<$<COMPILE_LANGUAGE:C>:-Wall;-Wextra;-fno-stack-protector>"
    "$<$<COMPILE_LANGUAGE:ASM>:-x;assembler-with-cpp;-integrated-as>")
target_link_options(userspace_options INTERFACE
    -nostdlib -static -fuse-ld=lld
    "LINKER:--build-id=none")

if(OS_ARCH STREQUAL "riscv64")
    target_compile_options(userspace_options INTERFACE
        -march=rv64imac_zicfilp1p0 -menable-experimental-extensions -fcf-protection=branch
        -mcf-branch-label-scheme=unlabeled
        -mabi=lp64 -mcmodel=medany -mno-relax)
    target_link_options(userspace_options INTERFACE
        -march=rv64imac_zicfilp1p0 -menable-experimental-extensions
        -mabi=lp64
        "LINKER:--no-relax")
elseif(OS_ARCH STREQUAL "x86_64")
    target_compile_options(userspace_options INTERFACE
        -mno-red-zone -mgeneral-regs-only -masm=intel)
elseif(OS_ARCH STREQUAL "aarch64")
    target_compile_options(userspace_options INTERFACE
        -mgeneral-regs-only)
endif()

set(USERSPACE_LINKER_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/libs/libmoss/linker.ld")
target_link_options(userspace_options INTERFACE "LINKER:-T,${USERSPACE_LINKER_SCRIPT}")
target_include_directories(userspace_options INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/libmoss/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/libsyscall/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/libfsd/include"
)
target_link_libraries(userspace_options INTERFACE common)

add_library(libmoss STATIC
    libs/libmoss/src/exit.c
    libs/libmoss/src/log.c
    libs/libmoss/src/malloc.c
    libs/libmoss/src/memory_range.c
    libs/libmoss/src/string.c
    libs/libmoss/src/memory.c
    libs/libmoss/src/vm.c
)
target_link_libraries(libmoss PUBLIC userspace_options)

add_library(userspace_crt OBJECT libs/libmoss/crt0.S)
target_link_libraries(userspace_crt PUBLIC userspace_options)

find_program(PYTHON NAMES python3 python REQUIRED)

# User-space libraries and program subdirectories
add_subdirectory(libs/libfsd)
add_subdirectory(libs/libprogram)
add_subdirectory(libs/libnamespace)
add_subdirectory(libs/libpci)
add_subdirectory(libs/libvirtio)
add_subdirectory(libs/librng)
add_subdirectory(libs/libblk)
add_subdirectory(libs/libserial)
add_subdirectory(libs/libservices)
add_subdirectory(services/initd)
add_subdirectory(services/ext2d)
add_subdirectory(services/fatd)
add_subdirectory(services/goldfishrtcd)
add_subdirectory(services/ns16550d)
add_subdirectory(services/partd)
add_subdirectory(services/pcid)
add_subdirectory(services/virtioblkd)
add_subdirectory(services/virtioconsoled)
add_subdirectory(services/virtiorngd)
add_subdirectory(programs/hello)
add_subdirectory(programs/shell)
add_subdirectory(tests/systemtest)
add_subdirectory(tests/testchild)
add_subdirectory(tests/testconsole)
if(TARGET mlibc)
    add_subdirectory(tests/mlibctest)
endif()

set(INITRAMFS_ARCHIVE "${PROJECT_BINARY_DIR}/initramfs.cpio" CACHE FILEPATH
    "Path to generated initramfs CPIO archive")

# Package programs and files into a CPIO newc archive. Each entry is a target,
# or name=target / name=path to give it another path in the archive.
function(add_initramfs output)
    set(entries)
    set(deps)
    foreach(item IN LISTS ARGN)
        string(REGEX MATCH "^([^=]+)=(.+)$" renamed "${item}")
        if(renamed)
            set(name "${CMAKE_MATCH_1}")
            set(source "${CMAKE_MATCH_2}")
        else()
            set(name "${item}")
            set(source "${item}")
        endif()
        if(TARGET "${source}")
            list(APPEND entries "--entry" "$<TARGET_FILE:${source}>:${name}")
        else()
            list(APPEND entries "--entry" "${source}:${name}")
        endif()
        list(APPEND deps "${source}")
    endforeach()
    add_custom_command(
        OUTPUT "${output}"
        COMMAND "${PYTHON}" "${PROJECT_SOURCE_DIR}/cmake/create_cpio.py"
            --output "${output}"
            ${entries}
        DEPENDS ${deps} "${PROJECT_SOURCE_DIR}/cmake/create_cpio.py"
        COMMENT "Generating CPIO newc initramfs archive (${output})"
        VERBATIM
    )
endfunction()

set(SERVICES ext2d fatd goldfishrtcd ns16550d partd pcid virtioblkd virtioconsoled virtiorngd)
file(GLOB_RECURSE INITRAMFS_FILES CONFIGURE_DEPENDS
    RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}/initramfs"
    "${CMAKE_CURRENT_SOURCE_DIR}/initramfs/*")
set(INITRAMFS_EXTRA_ENTRIES)
foreach(rel_path IN LISTS INITRAMFS_FILES)
    list(APPEND INITRAMFS_EXTRA_ENTRIES
        "${rel_path}=${CMAKE_CURRENT_SOURCE_DIR}/initramfs/${rel_path}")
endforeach()
add_initramfs("${INITRAMFS_ARCHIVE}" initd shell ${SERVICES} ${INITRAMFS_EXTRA_ENTRIES})
# The kernel starts whatever is called initd.
set(TEST_INITRAMFS_ARCHIVE "${PROJECT_BINARY_DIR}/initramfs-test.cpio")
add_initramfs("${TEST_INITRAMFS_ARCHIVE}" initd=systemtest testchild ${SERVICES})

# A disk for the run and debug targets, which keeps what is written to it.
find_program(MKE2FS mke2fs PATHS /sbin /usr/sbin)
find_program(E2FSCK e2fsck PATHS /sbin /usr/sbin)
find_program(DEBUGFS debugfs PATHS /sbin /usr/sbin)
if(MKE2FS AND E2FSCK AND DEBUGFS)
    set(DEFAULT_DISK "${PROJECT_BINARY_DIR}/disk.img" CACHE INTERNAL "")
    set(disk_programs hello)
    if(TARGET lua)
        list(APPEND disk_programs lua)
    endif()
    set(disk_entries)
    foreach(program IN LISTS disk_programs)
        list(APPEND disk_entries "${program}=$<TARGET_FILE:${program}>")
    endforeach()
    add_custom_target(disk
        COMMAND "${PYTHON}" "${PROJECT_SOURCE_DIR}/cmake/update_disk.py"
            --image "${DEFAULT_DISK}" --files "${CMAKE_CURRENT_SOURCE_DIR}/disk"
            ${disk_entries}
        DEPENDS ${disk_programs}
        VERBATIM)
else()
    message(STATUS "No default disk, which needs mke2fs, e2fsck and debugfs")
endif()

add_custom_target(initramfs ALL
    DEPENDS "${INITRAMFS_ARCHIVE}" "${TEST_INITRAMFS_ARCHIVE}")
