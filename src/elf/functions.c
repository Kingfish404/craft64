#include "elf/elf.h"
#include "base/checked.h"
#include "base/endian.h"
#include <string.h>

void c64_function_add(const c64_elf *elf, c64_functions *functions, uint64_t relative_pc) {
    uint64_t pc;
    if (functions->count == C64_FUNCTION_LIMIT || relative_pc % 4 ||
        !c64_add_u64(relative_pc, elf->bias, &pc))
        return;
    size_t lo = 0, hi = elf->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (elf->loads[mid].address <= pc)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (!lo)
        return;
    const c64_file_segment *s = &elf->loads[lo - 1];
    if (!(s->permissions & C64_PERM_EXEC) || s->filesz < 4 || pc - s->address > s->filesz - 4)
        return;
    lo = 0;
    hi = functions->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (functions->addresses[mid] < pc)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo < functions->count && functions->addresses[lo] == pc)
        return;
    memmove(functions->addresses + lo + 1, functions->addresses + lo,
            (functions->count - lo) * sizeof(pc));
    functions->addresses[lo] = pc;
    ++functions->count;
}

static bool section(c64_byte_span file, const uint8_t *sh, c64_byte_span *out) {
    return c64_file_span(file, c64_load_le64(sh + 24), c64_load_le64(sh + 32), out);
}

static bool named(c64_byte_span names, uint32_t offset, const char *wanted) {
    size_t len = strlen(wanted) + 1;
    return offset <= names.size && len <= names.size - offset &&
           memcmp(names.data + offset, wanted, len) == 0;
}

void c64_elf_functions(const c64_elf *elf, c64_functions *functions) {
    c64_function_add(elf, functions, elf->entry - elf->bias);
    if (elf->unwind_header.size)
        c64_elf_unwind(elf, functions, elf->unwind_header, elf->unwind_address, true);
    const uint8_t *h = elf->file.data;
    size_t count = c64_load_le16(h + 60), names_index = c64_load_le16(h + 62);
    c64_byte_span table, names = {0};
    if (c64_load_le16(h + 58) != 64 ||
        !c64_file_span(elf->file, c64_load_le64(h + 40), count * 64, &table))
        return;
    if (names_index < count)
        (void)section(elf->file, table.data + names_index * 64, &names);
    size_t budget = 65536;
    bool scanned_unwind = false;
    for (size_t i = 0; i < count && functions->count < C64_FUNCTION_LIMIT; ++i) {
        const uint8_t *sh = table.data + i * 64;
        uint32_t type = c64_load_le32(sh + 4), name = c64_load_le32(sh);
        uint64_t base = c64_load_le64(sh + 16);
        c64_byte_span data;
        if (!section(elf->file, sh, &data))
            continue;
        if ((type == 2 || type == 11) && c64_load_le64(sh + 56) == 24) {
            for (size_t j = 0; j < data.size / 24 && budget; ++j, --budget) {
                const uint8_t *sym = data.data + 24 * j;
                unsigned kind = sym[4] & 15u;
                if ((kind == 2 || kind == 10) && c64_load_le16(sym + 6))
                    c64_function_add(elf, functions, c64_load_le64(sym + 8));
            }
        } else if (type == 1 && !scanned_unwind && named(names, name, ".eh_frame")) {
            scanned_unwind = true;
            c64_elf_unwind(elf, functions, data, base, false);
        } else if (type == 1 && (named(names, name, ".plt") || named(names, name, ".plt.sec"))) {
            bool secure = named(names, name, ".plt.sec");
            uint32_t previous = 0;
            c64_function_add(elf, functions, base);
            for (size_t j = 0; j < data.size / 4 && budget; ++j, --budget) {
                uint32_t insn = c64_load_le32(data.data + j * 4);
                if ((secure || j >= 8) && (insn & 0x9f00001fu) == 0x90000010u) {
                    uint64_t pc;
                    if (c64_add_u64(base, 4 * (j - (size_t)(previous == 0xd503245fu)), &pc))
                        c64_function_add(elf, functions, pc);
                }
                previous = insn;
            }
        }
    }
}
