# Keep source lists explicit. Add shared .c files here and architecture .c/.S
# files in arch/<architecture>/CMakeLists.txt using list(APPEND ...).
set(KERNEL_SOURCES)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/arch/${OS_ARCH}/CMakeLists.txt")
    include("${CMAKE_CURRENT_SOURCE_DIR}/arch/${OS_ARCH}/CMakeLists.txt")
endif()

set(linker_script "${CMAKE_CURRENT_SOURCE_DIR}/arch/${OS_ARCH}/linker.ld")
if(KERNEL_SOURCES)
    list(APPEND KERNEL_SOURCES core/kmain.c core/console.c core/panic.c core/memory.c proc/init.c proc/capabilities.c proc/process.c proc/task.c proc/elf_loader.c smp/smp.c sched/sched.c sched/run_queue.c sched/wait.c memory/init.c memory/memory_map.c memory/pmm.c memory/vmm.c memory/direct_map.c memory/boot_alloc.c memory/kmem_cache.c memory/kmem_slab.c memory/budget.c memory/kernel_stack.c syscall/syscall.c initramfs/initramfs.c ipc/channel.c ipc/futex.c ipc/notification.c dma/dma.c dma/iova.c iommu/iommu.c iommu/fdt.c iommu/discovery.c irq/irq.c firmware/device_tree.c memory/memory_range.c memory/frame.c memory/user_copy.c memory/user_space.c dma/frame.c pci/host_bridge.c)
    if(EXISTS "${linker_script}")
        add_executable(kernel ${KERNEL_SOURCES})
        set_target_properties(kernel PROPERTIES SUFFIX .elf
            RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
        target_link_options(kernel PRIVATE "LINKER:-T,${linker_script}")
        set_property(TARGET kernel APPEND PROPERTY LINK_DEPENDS "${linker_script}")
    else()
        message(FATAL_ERROR "Missing architecture linker script: ${linker_script}")
    endif()
    target_link_libraries(kernel PRIVATE kernel_options)
    # Headers private to the selected architecture implementation, such as
    # riscv64/sbi.h, are not part of the shared kernel include interface.
    target_include_directories(kernel PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/arch/${OS_ARCH}")
    if(OS_ARCH STREQUAL "riscv64")
        set(run_dependencies kernel)
        set(run_extra_args)
        if(TARGET initramfs)
            list(APPEND run_dependencies initramfs)
        endif()
        if(INITRAMFS_ARCHIVE)
            list(APPEND run_extra_args "-DINITRAMFS=${INITRAMFS_ARCHIVE}")
        endif()
        set(QEMU_DISK "" CACHE STRING
            "Raw disk image for the run and debug targets, none, or empty for the default")
        set(run_disk "${QEMU_DISK}")
        if(run_disk STREQUAL "none")
            set(run_disk "")
        elseif(run_disk STREQUAL "" AND TARGET disk)
            set(run_disk "${DEFAULT_DISK}")
            list(APPEND run_dependencies disk)
        endif()
        set(QEMU_EXTRA_DISK "" CACHE STRING
            "Raw image of a second disk for the run and debug targets, or empty")
        set(QEMU_BOOT_ARGS "" CACHE STRING
            "Boot arguments for the run and debug targets, none, or empty for the default")
        set(run_boot_args "${QEMU_BOOT_ARGS}")
        if(run_boot_args STREQUAL "none")
            set(run_boot_args "")
        elseif(run_boot_args STREQUAL "")
            # The label of the default disk.
            set(run_boot_args "root=label:moss_root")
        endif()
        foreach(mode IN ITEMS run debug)
            add_custom_target(${mode}
                COMMAND "${CMAKE_COMMAND}"
                    "-DKERNEL_ELF=$<TARGET_FILE:kernel>"
                    ${run_extra_args}
                    "-DDISK=${run_disk}"
                    "-DEXTRA_DISK=${QEMU_EXTRA_DISK}"
                    "-DBOOT_ARGS=${run_boot_args}"
                    "-DMODE=${mode}"
                    -P "${PROJECT_SOURCE_DIR}/cmake/run-riscv64.cmake"
                DEPENDS ${run_dependencies}
                USES_TERMINAL
                VERBATIM)
        endforeach()
    endif()
else()
    add_custom_target(kernel
        COMMAND "${CMAKE_COMMAND}" -E echo
            "No kernel sources yet. Add sources to kernel/CMakeLists.txt.")
    message(STATUS "No kernel sources yet; no kernel ELF will be produced")
endif()
