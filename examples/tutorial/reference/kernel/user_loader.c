#include "user_loader.h"

#define TU_USER_ENTRY 0x10000ULL

extern u8 trampoline[];

static int tu_load_segment(TuTask *task, const u8 *image, size_t bytes,
                           const elf64_phdr_t *segment)
{
    u8 permissions = PTE_U | PTE_R;
    u64 limit = TU_USER_STACK_TOP - 2U * PAGE_SIZE;

    if (segment->p_filesz > segment->p_memsz ||
        segment->p_offset > bytes ||
        segment->p_filesz > bytes - segment->p_offset ||
        segment->p_vaddr < TU_USER_ENTRY ||
        segment->p_vaddr >= limit ||
        segment->p_memsz > limit - segment->p_vaddr ||
        (segment->p_vaddr & (PAGE_SIZE - 1U)) ||
        (segment->p_flags & ~(PF_R | PF_W | PF_X)) ||
        !(segment->p_flags & PF_R) ||
        ((segment->p_flags & PF_W) &&
         (segment->p_flags & PF_X)))
        return -1;
    if (segment->p_flags & PF_W)
        permissions |= PTE_W;
    if (segment->p_flags & PF_X)
        permissions |= PTE_X;
    for (u64 offset = 0; offset < segment->p_memsz;
         offset += PAGE_SIZE) {
        u64 physical;

        if (tu_task_allocate_page(task, TU_PAGE_USER, &physical) != 0)
            return -1;
        if (offset < segment->p_filesz) {
            u64 count = segment->p_filesz - offset;

            if (count > PAGE_SIZE)
                count = PAGE_SIZE;
            memcpy((void *)physical,
                   image + segment->p_offset + offset, count);
        }
        if (tu_task_map_page(task, segment->p_vaddr + offset,
                             physical, permissions) != 0)
            return -1;
    }
    return 0;
}

int tu_user_load_elf(TuTask *task, const u8 *image, size_t bytes)
{
    const elf64_ehdr_t *header;
    bool entry_mapped = false;
    u64 physical;

    if (!task || !image || bytes < sizeof(elf64_ehdr_t) ||
        ((u64)image & (_Alignof(elf64_ehdr_t) - 1U)))
        return -1;
    header = (const elf64_ehdr_t *)image;
    if (header->e_ident[0] != 0x7f || header->e_ident[1] != 'E' ||
        header->e_ident[2] != 'L' || header->e_ident[3] != 'F' ||
        header->e_ident[EI_CLASS] != ELFCLASS64 ||
        header->e_ident[5] != 1U ||
        header->e_type != 2U || header->e_machine != EM_RISCV ||
        header->e_entry != TU_USER_ENTRY ||
        header->e_ehsize != sizeof(elf64_ehdr_t) ||
        header->e_phentsize != sizeof(elf64_phdr_t) ||
        !header->e_phnum || header->e_phnum > 16U ||
        header->e_phoff > bytes ||
        (header->e_phoff & (_Alignof(elf64_phdr_t) - 1U)) ||
        header->e_phnum >
            (bytes - header->e_phoff) / sizeof(elf64_phdr_t))
        return -1;
    for (u32 index = 0; index < header->e_phnum; ++index) {
        const elf64_phdr_t *segment =
            (const elf64_phdr_t *)(image + header->e_phoff +
                                   index * sizeof(elf64_phdr_t));

        if (segment->p_type != PT_LOAD)
            continue;
        if (segment->p_filesz > segment->p_memsz)
            return -1;
        if (!segment->p_memsz)
            continue;
        if ((segment->p_flags & PF_X) &&
            segment->p_vaddr <= header->e_entry &&
            header->e_entry - segment->p_vaddr < segment->p_memsz)
            entry_mapped = true;
        if (tu_load_segment(task, image, bytes, segment) != 0)
            return -1;
    }
    if (!entry_mapped ||
        tu_task_map_page(task, TRAMPOLINE, (u64)trampoline,
                         PTE_R | PTE_X) != 0 ||
        tu_task_allocate_page(task, TU_PAGE_TRAP, &physical) != 0)
        return -1;
    task->trap = (TuTrapContext *)physical;
    if (tu_task_map_page(task, TRAPFRAME, physical,
                         PTE_R | PTE_W) != 0 ||
        tu_task_allocate_page(task, TU_PAGE_USER, &physical) != 0 ||
        tu_task_map_page(task, TU_USER_STACK_TOP - PAGE_SIZE, physical,
                         PTE_U | PTE_R | PTE_W) != 0)
        return -1;
    task->entry = header->e_entry;
    task->user_stack_top = TU_USER_STACK_TOP;
    return 0;
}
