#include "elf/elf.h"

c64_status c64_elf_map(c64_vm *vm, const c64_elf *main, const c64_elf *interp,
                       c64_image_info *out) {
    if (!vm || !main || !out || !main->count)
        return C64_ERR_ARGUMENT;
    if ((main->interpreter != nullptr) != (interp != nullptr) ||
        (main->needs_libraries && !interp) ||
        (interp && (interp->type != 3 || interp->interpreter || !interp->count ||
                    interp->pages > C64_IMAGE_PAGES - main->pages)))
        return C64_ERR_FORMAT;
    c64_vm *staged = nullptr, *linker = nullptr;
    c64_status st =
        c64_vm_stage_file(48, main->file, main->loads, main->count, main->pages, &staged);
    if (st == C64_OK && interp) {
        st = c64_vm_stage_file(48, interp->file, interp->loads, interp->count, interp->pages,
                               &linker);
        if (st == C64_OK)
            st = c64_vm_install(staged, linker, false);
    }
    if (st == C64_OK)
        st = c64_vm_install(vm, staged, false);
    c64_vm_destroy(linker);
    c64_vm_destroy(staged);
    if (st == C64_OK)
        *out = (c64_image_info){.pc = interp ? interp->entry : main->entry,
                                .entry = main->entry,
                                .base = interp ? interp->bias : 0,
                                .phdr = main->phdr,
                                .heap = main->end,
                                .phnum = main->phnum};
    return st;
}
