#include <program/program.h>

#include <string.h>
#include <syscall.h>
#include <vm.h>
#include <common/elf.h>

static int load_segment(const uint8_t* elf, size_t elf_size,
                        const struct elf64_phdr* segment, uint32_t vspace) {
  // Only guard the arithmetic here; the kernel checks the addresses themselves.
  if (segment->p_vaddr > UINTPTR_MAX - FRAME_SIZE ||
      segment->p_memsz > UINTPTR_MAX - FRAME_SIZE - segment->p_vaddr ||
      segment->p_filesz > segment->p_memsz || segment->p_offset > elf_size ||
      segment->p_filesz > elf_size - segment->p_offset) {
    return SYS_ERR_INVALID_ARG;
  }
  uintptr_t start = segment->p_vaddr & ~(uintptr_t)(FRAME_SIZE - 1);
  size_t offset = segment->p_vaddr - start;
  size_t pages = (offset + segment->p_memsz + FRAME_SIZE - 1) / FRAME_SIZE;

  uint32_t frame;
  int err = sys_frame_alloc(pages, CAP_SLOT_ANY, &frame);
  if (err != SYS_OK) {
    return err;
  }
  // New frames are zeroed, which covers .bss.
  void* contents;
  err = vm_map(frame, 0, MAP_TO_END, PROT_READ | PROT_WRITE, &contents);
  if (err == SYS_OK) {
    memcpy((uint8_t*)contents + offset, elf + segment->p_offset,
           segment->p_filesz);
    err = vm_unmap(contents, pages * FRAME_SIZE);
  }
  if (err == SYS_OK) {
    uint32_t permissions = ((segment->p_flags & PF_R) ? PROT_READ : 0) |
                           ((segment->p_flags & PF_W) ? PROT_WRITE : 0) |
                           ((segment->p_flags & PF_X) ? PROT_EXEC : 0);
    err =
        sys_vspace_map(vspace, frame, start, 0, MAP_TO_END, permissions, NULL);
  }
  // On success, being mapped into the program keeps the memory allocated.
  sys_cap_delete(frame);
  return err;
}

static int load_segments(const uint8_t* elf, size_t elf_size,
                         struct program* program) {
  // Archive members are only aligned to four bytes, so copy the headers.
  struct elf64_ehdr header;
  if (elf_size < sizeof(header)) {
    return SYS_ERR_INVALID_ARG;
  }
  memcpy(&header, elf, sizeof(header));
  if (header.e_ident[EI_MAG0] != ELFMAG0 ||
      header.e_ident[EI_MAG1] != ELFMAG1 ||
      header.e_ident[EI_MAG2] != ELFMAG2 ||
      header.e_ident[EI_MAG3] != ELFMAG3 ||
      header.e_ident[EI_CLASS] != ELFCLASS64 ||
      header.e_ident[EI_DATA] != ELFDATA2LSB || header.e_type != ET_EXEC ||
      header.e_machine != EM_NATIVE ||
      header.e_phentsize != sizeof(struct elf64_phdr) ||
      header.e_phoff > elf_size ||
      header.e_phnum * sizeof(struct elf64_phdr) > elf_size - header.e_phoff) {
    return SYS_ERR_INVALID_ARG;
  }
  for (size_t i = 0; i < header.e_phnum; ++i) {
    struct elf64_phdr segment;
    memcpy(&segment, elf + header.e_phoff + i * sizeof(segment),
           sizeof(segment));
    if (segment.p_type != PT_LOAD || segment.p_memsz == 0) {
      continue;
    }
    int err = load_segment(elf, elf_size, &segment, program->vspace);
    if (err != SYS_OK) {
      return err;
    }
  }
  program->entry = header.e_entry;
  return SYS_OK;
}

int program_load(const void* elf, size_t elf_size, size_t reserved,
                 size_t limit, struct program* out) {
  int err = sys_vspace_create(reserved, limit, CAP_SLOT_ANY, &out->vspace);
  if (err != SYS_OK) {
    return err;
  }
  err = sys_cnode_create(out->vspace, CAP_SLOT_ANY, &out->cnode);
  if (err != SYS_OK) {
    sys_vspace_destroy(out->vspace);
    return err;
  }
  err = load_segments(elf, elf_size, out);
  if (err == SYS_OK) {
    err = program_grant(out, out->vspace, CAP_SLOT_VSPACE);
  }
  if (err == SYS_OK) {
    err = program_grant(out, out->cnode, CAP_SLOT_CNODE);
  }
  if (err != SYS_OK) {
    program_destroy(out);
  }
  return err;
}

int program_grant(const struct program* program, uint32_t slot,
                  uint32_t program_slot) {
  return sys_cap_copy(slot, program->cnode, program_slot, 0, NULL);
}

int program_give(const struct program* program, uint32_t slot,
                 uint32_t program_slot) {
  int err = sys_cap_move(slot, program->cnode, program_slot, NULL);
  if (err != SYS_OK) {
    sys_cap_delete(slot);
  }
  return err;
}

int program_start(const struct program* program) {
  uint32_t task;
  int err =
      sys_task_create(program->vspace, program->entry, 0, CAP_SLOT_ANY, &task);
  if (err == SYS_OK) {
    err = program_grant(program, task, CAP_SLOT_TASK);
    if (err == SYS_OK) {
      // Zero keeps the default priority.
      err = sys_task_start(task, 0);
    }
    sys_cap_delete(task);
  }
  if (err != SYS_OK) {
    program_destroy(program);
    return err;
  }
  sys_cap_delete(program->cnode);
  sys_cap_delete(program->vspace);
  return SYS_OK;
}

void program_destroy(const struct program* program) {
  sys_cap_delete(program->cnode);
  sys_vspace_destroy(program->vspace);
}
