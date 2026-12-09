#include "elf/elf.h"
#include "base/checked.h"
#include "base/endian.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    c64_byte_span data;
    size_t pos;
    uint64_t base;
} reader;

static bool leb(reader *r, uint64_t *out) {
    uint64_t value = 0;
    for (unsigned shift = 0; shift < 64 && r->pos < r->data.size; shift += 7) {
        unsigned b = r->data.data[r->pos++];
        if (shift == 63 && (b & 0x7e))
            return false;
        value |= (uint64_t)(b & 127) << shift;
        if (!(b & 128)) {
            *out = value;
            return true;
        }
    }
    return false;
}

/* Only direct, fixed-width addresses can name a PC without guest memory. */
static bool pointer(reader *r, unsigned encoding, uint64_t data_base, uint64_t *out) {
    unsigned format = encoding & 15, application = encoding & 0xf0;
    uint64_t origin = 0;
    if (application == 0x10) {
        if (!c64_add_u64(r->base, r->pos, &origin))
            return false;
    } else if (application == 0x30)
        origin = data_base;
    else if (application)
        return false;
    unsigned width;
    switch (format) {
    case 2:
    case 10:
        width = 2;
        break;
    case 3:
    case 11:
        width = 4;
        break;
    case 0:
    case 4:
    case 12:
        width = 8;
        break;
    default:
        return false;
    }
    if (width > r->data.size - r->pos)
        return false;
    const uint8_t *p = r->data.data + r->pos;
    r->pos += width;
    uint64_t raw = width == 2 ? c64_load_le16(p) : width == 4 ? c64_load_le32(p) : c64_load_le64(p);
    if ((format & 8) && (p[width - 1] & 128)) {
        if (width < 8)
            raw |= UINT64_MAX << (width * 8);
        uint64_t magnitude = 0 - raw;
        if (origin < magnitude)
            return false;
        *out = origin - magnitude;
        return true;
    }
    return c64_add_u64(origin, raw, out);
}

static int cie_format(c64_byte_span data) {
    if (data.size < 2 || (data.data[0] != 1 && data.data[0] != 3))
        return -1;
    const uint8_t *aug = data.data + 1, *end = memchr(aug, 0, data.size - 1);
    if (!end)
        return -1;
    reader r = {data, (size_t)(end - data.data) + 1, 0};
    uint64_t n;
    if (!leb(&r, &n) || !leb(&r, &n))
        return -1;
    if (data.data[0] == 1) {
        if (r.pos == data.size)
            return -1;
        ++r.pos;
    } else if (!leb(&r, &n))
        return -1;
    if (aug == end)
        return 0;
    if (*aug++ != 'z' || !leb(&r, &n) || n > data.size - r.pos)
        return -1;
    r.data.size = r.pos + (size_t)n;
    unsigned encoding = 0;
    while (aug < end) {
        unsigned letter = *aug++;
        if (letter == 'S' || letter == 'B')
            continue;
        if (r.pos >= r.data.size)
            return -1;
        unsigned value = r.data.data[r.pos++];
        if (letter == 'R')
            encoding = value;
        else if (letter == 'P') {
            if (!pointer(&r, value & 7, 0, &n))
                return -1;
        } else if (letter != 'L')
            return -1;
    }
    return (int)encoding;
}

typedef struct {
    size_t offset;
    unsigned encoding;
} cie;

void c64_elf_unwind(const c64_elf *elf, c64_functions *functions, c64_byte_span bytes,
                    uint64_t section_address, bool header) {
    reader r = {bytes, 4, section_address};
    if (bytes.size < 4)
        return;
    if (header) {
        uint64_t unused, count, pc;
        if (bytes.data[0] != 1 || !pointer(&r, bytes.data[1], section_address, &unused) ||
            !pointer(&r, bytes.data[2], section_address, &count))
            return;
        for (size_t i = 0; i < count && i < 65536; ++i) {
            if (!pointer(&r, bytes.data[3], section_address, &pc) ||
                !pointer(&r, bytes.data[3], section_address, &unused))
                break;
            c64_function_add(elf, functions, pc);
        }
        return;
    }
    size_t limit = bytes.size / 8;
    if (limit > 65536)
        limit = 65536;
    cie *cies = calloc(limit, sizeof(*cies));
    if (!cies)
        return;
    size_t used = 0, offset = 0;
    for (size_t i = 0; i < limit && bytes.size - offset >= 8; ++i) {
        uint32_t len = c64_load_le32(bytes.data + offset);
        if (len < 4 || len > bytes.size - offset - 4 || len == UINT32_MAX)
            break;
        uint32_t id = c64_load_le32(bytes.data + offset + 4);
        size_t end = offset + 4 + len;
        if (!id) {
            int enc = cie_format((c64_byte_span){bytes.data + offset + 8, len - 4});
            if (enc >= 0)
                cies[used++] = (cie){offset, (unsigned)enc};
        } else if (id <= offset + 4) {
            size_t target = offset + 4 - id, lo = 0, hi = used;
            while (lo < hi) {
                size_t mid = lo + (hi - lo) / 2;
                if (cies[mid].offset < target)
                    lo = mid + 1;
                else
                    hi = mid;
            }
            if (lo < used && cies[lo].offset == target) {
                r.pos = offset + 8;
                r.data.size = end;
                uint64_t pc, range;
                if (pointer(&r, cies[lo].encoding, section_address, &pc) &&
                    pointer(&r, cies[lo].encoding & 7, 0, &range) && range)
                    c64_function_add(elf, functions, pc);
            }
        }
        offset = end;
    }
    free(cies);
}
