#include "elf/elf.h"
#include "base/checked.h"
#include "base/endian.h"
#include <stdlib.h>
#include <string.h>

#define VA_LIMIT (UINT64_C(1) << 48)

enum { PT_LOAD = 1, PT_DYNAMIC = 2, PT_INTERP = 3, PT_PHDR = 6, PT_GNU_EH_FRAME = 0x6474e550 };

static int compare_loads(const void *a, const void *b) {
    const c64_file_segment *left = a, *right = b;
    return (left->address > right->address) - (left->address < right->address);
}

static bool segment(c64_elf *elf, const uint8_t *p, uint64_t address, c64_byte_span data) {
    uint32_t flags = c64_load_le32(p + 4);
    uint64_t offset = c64_load_le64(p + 8), size = c64_load_le64(p + 40);
    uint64_t align = c64_load_le64(p + 48);
    if ((align > 1 &&
         ((align & (align - 1)) || address % align != offset % align || elf->bias % align)) ||
        flags > 7 || data.size > size || !c64_add_u64(address, elf->bias, &address) ||
        address > VA_LIMIT || size > VA_LIMIT - address)
        return false;
    if (size) {
        unsigned perm = ((flags & 4u) >> 2) | (flags & 2u) | ((flags & 1u) << 2);
        elf->loads[elf->count++] = (c64_file_segment){address, offset, data.size, size, perm};
    }
    return true;
}

static bool program_header(c64_elf *elf, uint32_t type, const uint8_t *p, bool *has_dynamic) {
    if (type != PT_LOAD && type != PT_DYNAMIC && type != PT_INTERP && type != PT_GNU_EH_FRAME)
        return true;
    uint64_t address = c64_load_le64(p + 16);
    c64_byte_span data;
    if (!c64_file_span(elf->file, c64_load_le64(p + 8), c64_load_le64(p + 32), &data))
        return false;
    switch (type) {
    case PT_LOAD:
        return segment(elf, p, address, data);
    case PT_DYNAMIC:
        if (*has_dynamic || data.size % 16 || data.size > c64_load_le64(p + 40))
            return false;
        *has_dynamic = true;
        for (size_t i = 0; i < data.size; i += 16) {
            uint64_t tag = c64_load_le64(data.data + i);
            if (!tag)
                return true;
            if (tag == 1)
                elf->needs_libraries = true;
        }
        return false;
    case PT_INTERP:
        if (elf->interpreter || data.size < 2 || data.size > 4096 || data.data[0] != '/' ||
            memchr(data.data, 0, data.size) != data.data + data.size - 1)
            return false;
        elf->interpreter = (const char *)data.data;
        break;
    default:
        elf->unwind_header = data;
        elf->unwind_address = address;
    }
    return true;
}

c64_status c64_elf_parse(c64_byte_span file, uint64_t dynamic_bias, c64_elf *out) {
    if (!out)
        return C64_ERR_ARGUMENT;
    *out = (c64_elf){0};
    const uint8_t *h = file.data;
    if (!h || file.size < 64 || memcmp(h, "\177ELF\2\1\1", 7) || c64_load_le16(h + 18) != 183 ||
        c64_load_le32(h + 20) != 1 || c64_load_le16(h + 52) != 64 || c64_load_le16(h + 54) != 56)
        return C64_ERR_FORMAT;
    c64_elf elf = {.file = file, .type = c64_load_le16(h + 16), .phnum = c64_load_le16(h + 56)};
    if (elf.type != 2 && elf.type != 3)
        return C64_ERR_FORMAT;
    elf.bias = elf.type == 3 ? dynamic_bias : 0;
    uint64_t offset = c64_load_le64(h + 32), length = (uint64_t)elf.phnum * 56;
    c64_byte_span table;
    if (!elf.phnum || offset < 64 || !c64_file_span(file, offset, length, &table) ||
        !c64_add_u64(elf.bias, c64_load_le64(h + 24), &elf.entry) || elf.entry % 4)
        return C64_ERR_FORMAT;
    elf.loads = calloc(elf.phnum, sizeof(*elf.loads));
    if (!elf.loads)
        return C64_ERR_NOMEM;
    bool declared_phdr = false, has_dynamic = false;
    for (size_t i = 0; i < table.size; i += 56) {
        const uint8_t *p = table.data + i;
        uint32_t type = c64_load_le32(p);
        if (type == PT_PHDR) {
            if (declared_phdr || c64_load_le64(p + 8) != offset ||
                c64_load_le64(p + 32) != length || c64_load_le64(p + 40) != length ||
                !c64_add_u64(elf.bias, c64_load_le64(p + 16), &elf.phdr))
                goto invalid;
            declared_phdr = true;
        } else if (!program_header(&elf, type, p, &has_dynamic))
            goto invalid;
    }
    qsort(elf.loads, elf.count, sizeof(*elf.loads), compare_loads);
    bool executable = false, covered_phdr = false;
    uint64_t previous_end = 0;
    for (size_t i = 0; i < elf.count; ++i) {
        const c64_file_segment *s = &elf.loads[i];
        if (s->address < previous_end)
            goto invalid;
        previous_end = s->address + s->memsz;
        uint64_t first = s->address & ~UINT64_C(4095);
        if (first < elf.end)
            first = elf.end;
        elf.end = (previous_end + 4095) & ~UINT64_C(4095);
        uint64_t pages = (elf.end - first) / C64_PAGE_SIZE;
        if (pages > C64_IMAGE_PAGES - elf.pages)
            goto invalid;
        elf.pages += (size_t)pages;
        if ((s->permissions & C64_PERM_EXEC) && elf.entry >= s->address &&
            elf.entry < previous_end && previous_end - elf.entry >= 4)
            executable = true;
        if ((s->permissions & C64_PERM_READ) && s->offset <= offset &&
            offset + length <= s->offset + s->filesz) {
            uint64_t address = s->address + (offset - s->offset);
            if (!declared_phdr || address == elf.phdr) {
                elf.phdr = address;
                covered_phdr = true;
            }
        }
    }
    if (!executable || ((elf.interpreter || declared_phdr) && !covered_phdr))
        goto invalid;
    *out = elf;
    return C64_OK;
invalid:
    free(elf.loads);
    return C64_ERR_FORMAT;
}

void c64_elf_destroy(c64_elf *elf) {
    free(elf->loads);
    *elf = (c64_elf){0};
}
