#include <proc/elf_loader.h>

#include <stdbool.h>
#include <arch/memory/layout.h>
#include <arch/memory/paging.h>
#include <asm/paging_info.h>
#include <common/elf.h>
#include <common/memory.h>
#include <core/console.h>
#include <memory/frame.h>
#include <memory/user_space.h>
#include <proc/process.h>
#include <proc/task.h>

#define _CONSOLE_LOG_SUBJECT "elf_loader"

int elf_load_bootstrap(struct process* proc, const void* elf_data,
                       size_t elf_size, struct elf_load_result* out_result) {
  if (proc == NULL || elf_data == NULL || out_result == NULL ||
      elf_size < sizeof(struct elf64_ehdr)) {
    return ELF_LOAD_ERR_INVALID_HEADER;
  }

  const struct elf64_ehdr* ehdr = (const struct elf64_ehdr*)elf_data;

  // Validate ELF magic bytes.
  if (ehdr->e_ident[EI_MAG0] != ELFMAG0 || ehdr->e_ident[EI_MAG1] != ELFMAG1 ||
      ehdr->e_ident[EI_MAG2] != ELFMAG2 || ehdr->e_ident[EI_MAG3] != ELFMAG3) {
    console_log(_CONSOLE_LOG_SUBJECT, "Invalid ELF magic bytes.\n");
    return ELF_LOAD_ERR_INVALID_HEADER;
  }

  // Validate 64-bit and little-endian encoding.
  if (ehdr->e_ident[EI_CLASS] != ELFCLASS64 ||
      ehdr->e_ident[EI_DATA] != ELFDATA2LSB) {
    console_log(_CONSOLE_LOG_SUBJECT, "Unsupported ELF class or encoding.\n");
    return ELF_LOAD_ERR_UNSUPPORTED;
  }

  // Validate executable type.
  if (ehdr->e_type != ET_EXEC) {
    console_log(_CONSOLE_LOG_SUBJECT, "ELF is not an executable.\n");
    return ELF_LOAD_ERR_UNSUPPORTED;
  }

  // Validate target machine architecture.
  if (ehdr->e_machine != EM_NATIVE) {
    console_log(_CONSOLE_LOG_SUBJECT,
                "ELF is for another architecture (machine %u).\n",
                (unsigned)ehdr->e_machine);
    return ELF_LOAD_ERR_UNSUPPORTED;
  }

  if (ehdr->e_phentsize < sizeof(struct elf64_phdr) || ehdr->e_phnum == 0) {
    console_log(_CONSOLE_LOG_SUBJECT,
                "Invalid program header table parameters.\n");
    return ELF_LOAD_ERR_CORRUPT;
  }

  size_t ph_table_size = (size_t)ehdr->e_phnum * ehdr->e_phentsize;
  if (ehdr->e_phoff > elf_size || ph_table_size > elf_size - ehdr->e_phoff) {
    console_log(_CONSOLE_LOG_SUBJECT,
                "Program header table exceeds file bounds.\n");
    return ELF_LOAD_ERR_CORRUPT;
  }

  if (ehdr->e_entry == 0 || ehdr->e_entry >= USER_STACK_TOP) {
    console_log(_CONSOLE_LOG_SUBJECT, "Invalid entry point: 0x%zx.\n",
                (size_t)ehdr->e_entry);
    return ELF_LOAD_ERR_CORRUPT;
  }

  bool loaded = false;
  for (elf64_half_t i = 0; i < ehdr->e_phnum; i++) {
    const struct elf64_phdr* phdr =
        (const struct elf64_phdr*)((const uint8_t*)elf_data + ehdr->e_phoff +
                                   (size_t)i * ehdr->e_phentsize);

    if (phdr->p_type != PT_LOAD) {
      continue;
    }

    if (phdr->p_memsz == 0) {
      continue;
    }

    if (phdr->p_memsz < phdr->p_filesz) {
      console_log(_CONSOLE_LOG_SUBJECT, "Segment memsz < filesz.\n");
      return ELF_LOAD_ERR_CORRUPT;
    }

    if (phdr->p_offset > elf_size ||
        phdr->p_filesz > elf_size - phdr->p_offset) {
      console_log(_CONSOLE_LOG_SUBJECT,
                  "Segment file range exceeds file bounds.\n");
      return ELF_LOAD_ERR_CORRUPT;
    }

    if (phdr->p_vaddr < PAGE_SIZE || phdr->p_vaddr >= USER_STACK_TOP ||
        phdr->p_memsz > USER_STACK_TOP - phdr->p_vaddr) {
      console_log(_CONSOLE_LOG_SUBJECT,
                  "Segment virtual address out of bounds: 0x%zx.\n",
                  (size_t)phdr->p_vaddr);
      return ELF_LOAD_ERR_CORRUPT;
    }

    virt_addr_t seg_start = align_down(phdr->p_vaddr, PAGE_SIZE);
    virt_addr_t seg_end = align_up(phdr->p_vaddr + phdr->p_memsz, PAGE_SIZE);
    size_t seg_size = seg_end - seg_start;

    uint8_t page_flags = PAGE_USER;
    if (phdr->p_flags & PF_R) {
      page_flags |= PAGE_READ;
    }
    if (phdr->p_flags & PF_W) {
      page_flags |= PAGE_WRITE | PAGE_READ;
    }
    if (phdr->p_flags & PF_X) {
      page_flags |= PAGE_EXEC;
    }

    if (!(page_flags & (PAGE_READ | PAGE_EXEC))) {
      console_log(_CONSOLE_LOG_SUBJECT, "Unsupported segment flags: 0x%x.\n",
                  (unsigned)phdr->p_flags);
      return ELF_LOAD_ERR_UNSUPPORTED;
    }

    struct frame_object* frame =
        frame_create(proc->budget, seg_size / PAGE_SIZE);
    if (frame == NULL) {
      console_log(_CONSOLE_LOG_SUBJECT,
                  "Failed to allocate physical memory for segment.\n");
      return ELF_LOAD_ERR_NOMEM;
    }

    if (phdr->p_filesz > 0) {
      size_t offset_in_page = phdr->p_vaddr - seg_start;
      frame_write(frame, offset_in_page,
                  (const uint8_t*)elf_data + phdr->p_offset, phdr->p_filesz);
    }

    // The mapping keeps the memory from here on.
    const struct frame_view view = {.frame = frame, .size = seg_size};
    int map_result = user_space_map_frame(&proc->memory_space, seg_start, view,
                                          page_flags, NULL);
    frame_release(frame);
    if (map_result != 0) {
      console_log(_CONSOLE_LOG_SUBJECT, "Failed to map segment at 0x%zx.\n",
                  (size_t)seg_start);
      return ELF_LOAD_ERR_MAP_FAILED;
    }
    loaded = true;
  }

  if (!loaded) {
    console_log(_CONSOLE_LOG_SUBJECT, "No loadable segments found.\n");
    return ELF_LOAD_ERR_CORRUPT;
  }

  out_result->entry_point = ehdr->e_entry;
  return ELF_LOAD_OK;
}
